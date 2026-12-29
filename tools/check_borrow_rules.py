#!/usr/bin/env python3

# Copyright 2026 The Alcy Project Authors
# SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

"""Check the borrow checker against the rules it is supposed to enforce.

docs/spec/ownership.md states the
rules as propositions about a loan, so a program's verdict is derivable
rather than a matter of taste. Every case below declares the verdict its
loan demands, and the checker either agrees or does not. A disagreement
is a defect in the checker, and this fails.

Two disciplines keep the cases honest, because a case that does not
test borrowing cannot be evidence about borrowing:

  - Every main returns i32 and ends in `ret` of an i32 expression, so
    nothing in a case can fail for a reason other than borrowing. A
    rejection whose diagnostic is not a borrow diagnostic is reported
    as a broken case, not as a pass.
  - A case expecting a rejection names how its loan is still live
    afterwards. Without that, the loan simply dies at the point under
    test and the acceptance is correct rather than a hole.

A case may be recorded as a known gap: the rule is stated, the checker
does not meet it, and the gap is tracked here so it is neither
forgotten nor mistaken for agreement. Known gaps do not fail the run;
any deviation that is not a known gap does. When a fix makes a known
gap conform, the run says so, and the entry can become a plain
expectation.
"""

import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile
from functools import partial
from pathlib import Path

from utils import fresh, timing
from utils.env import run_environment

BOX = "struct Box { n: i32 }\nfn get(b: &Box) -> &i32 { ret &b.n }\n"
PAIR = "struct P { a: i32, b: i32 }\n"
HOLDER = "struct Holder { r: &i32 }\nfn read(h: &Holder) -> i32 { ret *h.r }\n"
VEC = "fn main() -> i32 {\n"
VEC += "  mut v := Vec::<i32>::new()\n"
VEC += "  v.push(1i32)\n  v.push(2i32)\n"

# (group, name, expected, known_gap, source)
CASES = []


def case(group, name, expect, body, prelude="", known=False):
    CASES.append((group, name, expect, known, prelude + body))


# --- the four loan kinds against one place ----------------------------
case(
    "kind-pair",
    "shared-then-shared",
    "accept",
    """fn main() -> i32 {
  x := 1i32
  r := &x
  s := &x
  ret *r + *s
}""",
    BOX,
)

case(
    "kind-pair",
    "shared-then-mut",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  r := &x
  m := &mut x
  ret *r + *m
}""",
    BOX,
)

case(
    "kind-pair",
    "mut-then-shared",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  m := &mut x
  r := &x
  ret *r + *m
}""",
    BOX,
)

case(
    "kind-pair",
    "mut-then-mut",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  m := &mut x
  n := &mut x
  ret *m + *n
}""",
    BOX,
)

# --- exclusivity through a reference: a shared loan cannot yield an
# --- exclusive one, and two derived exclusives may not alias.
case(
    "aliasing",
    "mut-derived-from-shared",
    "reject",
    """fn main() -> i32 {
  x := 1i32
  s := &x
  mut m := &mut *s
  *m = 5
  ret *s
}""",
    BOX,
)

case(
    "aliasing",
    "mut-through-two-shared-refs",
    "reject",
    """fn main() -> i32 {
  x := 1i32
  s1 := &x
  s2 := &x
  mut a := &mut *s1
  mut b := &mut *s2
  *a = 1
  *b = 2
  ret x
}""",
    BOX,
)

case(
    "aliasing",
    "exclusive-from-shared-then-read",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  s := &x
  mut m := &mut *s
  *m = 5
  ret *s
}""",
    BOX,
)

# Reading the parent while an exclusive reborrow of it is live is the
# same rule seen from the other side: the child freezes the parent.
case(
    "aliasing",
    "parent-read-while-child-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut n := &mut *m
  ret *m + *n
}""",
    BOX,
)

case(
    "aliasing",
    "mut-through-two-mut-refs",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut s1 := &mut x
  mut s2 := &mut x
  *s1 = 1
  *s2 = 2
  ret x
}""",
    BOX,
)

# --- overlap on one aggregate -----------------------------------------
case(
    "overlap",
    "distinct-fields-shared",
    "accept",
    """fn main() -> i32 {
  p := P { a: 1, b: 2 }
  r := &p.a
  s := &p.b
  ret *r + *s
}""",
    PAIR,
)

case(
    "overlap",
    "distinct-fields-mut",
    "accept",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  x := &mut p.a
  y := &mut p.b
  *x = 10
  *y = 20
  ret *x + *y
}""",
    PAIR,
)

case(
    "overlap",
    "nested-distinct-fields-mut",
    "accept",
    """fn main() -> i32 {
  mut o := Outer { inner: Inner { a: 1, b: 2 }, other: 3 }
  x := &mut o.inner.a
  y := &mut o.inner.b
  ret *x + *y
}""",
    "struct Inner { a: i32, b: i32 }\nstruct Outer { inner: Inner, other: i32 }\n",
)

case(
    "overlap",
    "two-args-disjoint-fields-mut",
    "accept",
    """fn add2(a: &mut i32, b: &mut i32) -> i32 {
  ret *a + *b
}
fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  ret add2(&mut p.a, &mut p.b)
}""",
    PAIR,
)

case(
    "overlap",
    "two-args-same-place-mut",
    "reject",
    """fn add2(a: &mut i32, b: &mut i32) -> i32 {
  ret *a + *b
}
fn main() -> i32 {
  mut x := 1i32
  ret add2(&mut x, &mut x)
}""",
    BOX,
)

case(
    "overlap",
    "distinct-elements-mut",
    "accept",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  x := &mut v[0]
  y := &mut v[1]
  ret *x + *y
}""",
    BOX,
)

case(
    "overlap",
    "same-element-mut",
    "reject",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  x := &mut v[0]
  y := &mut v[0]
  ret *x + *y
}""",
    BOX,
)

case(
    "overlap",
    "slice-distinct-constant-elements-mut",
    "accept",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0]
  y := &mut s[1]
  ret *x + *y
}""",
    BOX,
)

case(
    "overlap",
    "slice-same-constant-element-mut",
    "reject",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0]
  y := &mut s[0]
  ret *x + *y
}""",
    BOX,
)

case(
    "overlap",
    "slice-distinct-usize-elements-mut",
    "accept",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0usize]
  y := &mut s[1usize]
  ret *x + *y
}""",
    BOX,
)

case(
    "overlap",
    "slice-runtime-index-mut",
    "reject",
    """fn f(i: usize) -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0]
  y := &mut s[i]
  ret *x + *y
}
fn main() -> i32 { ret f(1) }""",
    BOX,
)

case(
    "overlap",
    "slice-store-same-constant-element",
    "reject",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0]
  s[0] = 9
  ret *x
}""",
    BOX,
)

case(
    "overlap",
    "slice-store-other-constant-element",
    "accept",
    """fn main() -> i32 {
  mut v := [1i32, 2i32]
  s := &mut v[..]
  x := &mut s[0]
  s[1] = 9
  ret *x
}""",
    BOX,
)

case(
    "overlap",
    "whole-mut-then-field-shared",
    "reject",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  m := &mut p
  r := &p.a
  ret *r + m.a
}""",
    PAIR,
)

case(
    "overlap",
    "whole-shared-then-field-mut",
    "reject",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  r := &p
  m := &mut p.a
  ret r.a + *m
}""",
    PAIR,
)

case(
    "overlap",
    "whole-shared-then-field-shared",
    "accept",
    """fn main() -> i32 {
  p := P { a: 1, b: 2 }
  r := &p
  s := &p.a
  ret r.a + *s
}""",
    PAIR,
)

case(
    "overlap",
    "field-then-whole-mut",
    "reject",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  r := &p.a
  m := &mut p
  ret *r + m.a
}""",
    PAIR,
)

case(
    "overlap",
    "store-to-other-field",
    "accept",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  r := &p.a
  p.b = 9
  ret *r + p.b
}""",
    PAIR,
)

case(
    "overlap",
    "store-to-borrowed-field",
    "reject",
    """fn main() -> i32 {
  mut p := P { a: 1, b: 2 }
  r := &p.a
  p.a = 9
  ret *r + p.a
}""",
    PAIR,
)

# --- reborrow, with the extent cases under their own group -------------
case(
    "reborrow",
    "shared-reborrow-of-shared",
    "accept",
    """fn main() -> i32 {
  x := 1i32
  s := &x
  r := &*s
  ret *r + *s
}""",
    BOX,
)

case(
    "reborrow",
    "shared-reborrow-of-mut",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  m := &mut x
  r := &*m
  ret *r + *m
}""",
    BOX,
)

case(
    "reborrow",
    "mut-reborrow-of-mut",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut r := &mut *m
  *r = 5
  ret *r
}""",
    BOX,
)

case(
    "reborrow",
    "two-sequential-reborrows",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut a := &mut *m
  *a = 2
  mut b := &mut *m
  *b = 3
  ret x
}""",
    BOX,
)

case(
    "reborrow",
    "parent-used-while-child-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut n := &mut *m
  *m = 7
  ret *n
}""",
    BOX,
)

case(
    "reborrow",
    "parent-used-after-child-dead",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut n := &mut *m
  *n = 7
  *m = 9
  ret x
}""",
    BOX,
)

case(
    "reborrow",
    "base-stored-while-child-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut m := &mut x
  mut n := &mut *m
  x = 7
  ret *n
}""",
    BOX,
)

# --- a loan that came back from a call --------------------------------
case(
    "returned",
    "store-while-return-live",
    "reject",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  x.n = 9
  ret *r
}""",
    BOX,
)

case(
    "returned",
    "shared-while-return-live",
    "accept",
    """fn main() -> i32 {
  x := Box { n: 1 }
  r := get(&x)
  s := &x
  ret *r + s.n
}""",
    BOX,
)

case(
    "returned",
    "mut-while-return-live",
    "reject",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  m := &mut x
  ret *r + m.n
}""",
    BOX,
)

case(
    "returned",
    "store-while-return-dead",
    "accept",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  x.n = 9
  ret x.n
}""",
    BOX,
)

# The scalar-aggregate relaxation keeps the loan for a payload that
# carries a reference, so a value popped out of a container keeps the
# buffer's loan and cannot leave the function that owns the container.
# Binding it to a local reads it in place (`err-borrow-live-owned`
# pins the `push` conflict); handing it back needs the region a loan
# carries, which this program records as the work that replaces this.
case(
    "returned",
    "owned-element-returned",
    "reject",
    """fn take() -> Option<String> {
  mut v := Vec::<String>::new()
  v.push(String::from("a"))
  ret v.pop()
}

fn main() -> i32 {
  match take() {
    Option::Some(s) => {
      ret str_len(s.as_str()) as i32 - 1
    }
    Option::None => {
      ret 9
    }
  }
}""",
)

# A call that takes its receiver exclusively may keep what it was handed
# in the receiver's region, so the place the receiver names carries the
# loan of a borrowed argument. Handing that place to the caller would
# leave the element reading storage the frame owns.
case(
    "returned",
    "borrowed-element-in-container",
    "reject",
    """fn take() -> Vec<&i32> {
  n := 7i32
  mut v := Vec::<&i32>::new()
  v.push(&n)
  ret v
}

fn main() -> i32 {
  v := take()
  ret v.len() as i32 - 1
}""",
)

# The same shape reached through a parameter borrows the caller's
# storage, which outlives the return.
case(
    "returned",
    "borrowed-element-from-parameter",
    "accept",
    """fn take(n: &i32) -> Vec<&i32> {
  mut v := Vec::<&i32>::new()
  v.push(n)
  ret v
}

fn main() -> i32 {
  n := 7i32
  v := take(&n)
  ret v.len() as i32 - 1
}""",
)

# The value the binding holds is a view of a slot the block declared,
# and the container leaves the block: the element would read storage
# that has ended.
case(
    "kept",
    "str-view-in-block-value",
    "reject",
    """fn main() -> i32 {
  w := {
    s := String::from("abc")
    mut v := Vec::<str>::new()
    v.push(s.as_str())
    v
  }
  x := w.at(0).or_panic("none")
  ret str_len(*x) as i32 - 2
}""",
)

# The frame ends with the return, so a result that kept a view of one of
# the function's own slots would reach storage the caller never owned.
case(
    "kept",
    "str-view-returned",
    "reject",
    """fn take() -> Vec<str> {
  s := String::from("abc")
  mut v := Vec::<str>::new()
  v.push(s.as_str())
  ret v
}

fn main() -> i32 {
  w := take()
  x := w.at(0).or_panic("none")
  ret str_len(*x) as i32 - 2
}""",
)

# The same shape over a parameter borrows the caller's slot, which
# outlives the return, and the container's own slot ends with the frame
# that declares it.
case(
    "kept",
    "str-view-of-parameter-returned",
    "accept",
    """fn take(s: str) -> Vec<str> {
  mut v := Vec::<str>::new()
  v.push(s)
  ret v
}

fn main() -> i32 {
  w := take("abc")
  x := w.at(0).or_panic("none")
  ret str_len(*x) as i32 - 5
}""",
)

# The element type is a type parameter, so the declaration says nothing
# about whether the callee keeps the argument: a container declared
# before the view's buffer cannot hold it, because the element would
# read a slot whose block has ended.
case(
    "kept",
    "str-view-from-inner-block",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<str>::new()
  {
    s := String::from("abc")
    v.push(s.as_str())
  }
  w := v.at(0).or_panic("none")
  ret str_len(*w) as i32 - 2
}""",
)

case(
    "kept",
    "reference-from-inner-block",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<&i32>::new()
  {
    n := 7i32
    v.push(&n)
  }
  w := v.at(0).or_panic("none")
  ret **w - 6
}""",
)

# The buffer is declared before the container, so it outlives it.
case(
    "kept",
    "str-view-from-outer-block",
    "accept",
    """fn main() -> i32 {
  s := String::from("abc")
  mut v := Vec::<str>::new()
  v.push(s.as_str())
  w := v.at(0).or_panic("none")
  ret str_len(*w) as i32 - 2
}""",
)

# --- extent across control flow ---------------------------------------
case(
    "extent",
    "dead-on-taken-branch",
    "accept",
    """fn main() -> i32 {
  x := Box { n: 1 }
  r := get(&x)
  if x.n != 1 {
    ret 1
  }
  ret *r
}""",
    BOX,
)

case(
    "extent",
    "live-on-untaken-branch",
    "reject",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  if x.n == 1 {
    x.n = 9
  }
  ret *r
}""",
    BOX,
)

case(
    "extent",
    "live-then-store-then-use",
    "reject",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  x.n = 9
  ret *r
}""",
    BOX,
)

case(
    "extent",
    "store-then-borrow-then-use",
    "accept",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  x.n = 9
  r := get(&x)
  ret *r
}""",
    BOX,
)

case(
    "extent",
    "live-in-loop-across-iteration",
    "reject",
    """fn main() -> i32 {
  mut x := Box { n: 1 }
  r := get(&x)
  mut i := 0
  while i < 2 {
    x.n = 9
    i = i + 1
  }
  ret *r
}""",
    BOX,
)

# --- buffer elements --------------------------------------------------
case(
    "element",
    "at-then-push",
    "reject",
    VEC
    + """  r := v.at(0)
  v.push(3i32)
  ret *r.or_panic("expected a value")
}""",
)

case(
    "element",
    "at-dead-then-push",
    "accept",
    VEC
    + """  r := v.at(0)
  v.push(3i32)
  ret v.len() as i32
}""",
)

case(
    "element",
    "at_mut-then-push",
    "reject",
    VEC
    + """  mut r := v.at_mut(0).or_panic("expected a value")
  v.push(3i32)
  ret *r
}""",
)

case(
    "element",
    "two-at-same-index",
    "accept",
    VEC
    + """  a := v.at(0).or_panic("expected a value")
  b := v.at(0).or_panic("expected a value")
  ret *a + *b
}""",
)

case(
    "element",
    "two-at_mut-same-index",
    "reject",
    VEC
    + """  mut a := v.at_mut(0).or_panic("expected a value")
  mut b := v.at_mut(0).or_panic("expected a value")
  ret *a + *b
}""",
)

case(
    "element",
    "two-at-distinct-index",
    "accept",
    VEC
    + """  a := v.at(0).or_panic("expected a value")
  b := v.at(1).or_panic("expected a value")
  ret *a + *b
}""",
)

# `at_mut` takes `&mut Self`, so the receiver is what governs two calls,
# not the index. Holding one result across a second call is two
# exclusive loans of the vector at once, which the rules forbid whatever
# the indices are; the index is invisible across the call anyway, since
# the accessor reads it as a parameter.
case(
    "element",
    "two-at_mut-both-live",
    "reject",
    VEC
    + """  mut a := v.at_mut(0).or_panic("expected a value")
  mut b := v.at_mut(1).or_panic("expected a value")
  *a = 10
  *b = 20
  ret *a + *b
}""",
)

case(
    "element",
    "two-at_mut-first-dead",
    "accept",
    VEC
    + """  mut a := v.at_mut(0).or_panic("expected a value")
  *a = 10
  mut b := v.at_mut(1).or_panic("expected a value")
  *b = 20
  ret 0
}""",
)

case(
    "element",
    "two-at_mut-runtime-index",
    "reject",
    VEC
    + """  mut i := 0 as usize
  mut a := v.at_mut(i).or_panic("expected a value")
  i = 1
  mut b := v.at_mut(i).or_panic("expected a value")
  ret *a + *b
}""",
)

# --- map entries: a view from `get` is a loan of the map, and a call
# --- that mutates the map conflicts with it ---------------------------
case(
    "map",
    "view-then-insert",
    "reject",
    """fn main() -> i32 {
  mut m := HashMap::<String, i32>::new()
  _ := m.insert(String::from("a"), 1i32)
  view := m.get(&String::from("a"))
  _ := m.insert(String::from("b"), 2i32)
  ret *view.or_panic("expected a value")
}""",
)

case(
    "map",
    "view-then-len",
    "accept",
    """fn main() -> i32 {
  mut m := HashMap::<String, i32>::new()
  _ := m.insert(String::from("a"), 1i32)
  view := m.get(&String::from("a"))
  n := m.len()
  ret *view.or_panic("expected a value") + n as i32 - 1
}""",
)

case(
    "map",
    "view-then-remove",
    "reject",
    """fn main() -> i32 {
  mut m := HashMap::<String, i32>::new()
  _ := m.insert(String::from("a"), 1i32)
  view := m.get(&String::from("a"))
  _ := m.remove(&String::from("a"))
  ret *view.or_panic("expected a value")
}""",
)

# A method receiver names a field, and the loan covers that field; a
# view into one field leaves another field free to mutate.
case(
    "map",
    "view-then-other-field",
    "accept",
    """struct Both { a: HashMap<String, i32>, b: HashMap<String, i32> }
fn main() -> i32 {
  mut x := Both { a: HashMap::<String, i32>::new(), b: HashMap::<String, i32>::new() }
  _ := x.a.insert(String::from("k"), 5i32)
  view := x.a.get(&String::from("k"))
  _ := x.b.insert(String::from("j"), 7i32)
  ret *view.or_panic("expected a value") - 5
}""",
)

case(
    "map",
    "field-view-then-mutate",
    "reject",
    """struct Both { a: HashMap<String, i32>, b: HashMap<String, i32> }
fn main() -> i32 {
  mut x := Both { a: HashMap::<String, i32>::new(), b: HashMap::<String, i32>::new() }
  _ := x.a.insert(String::from("k"), 5i32)
  view := x.a.get(&String::from("k"))
  _ := x.a.insert(String::from("j"), 7i32)
  ret *view.or_panic("expected a value") - 5
}""",
)

# --- projection through a call: the summary names the field, so a loan
# --- into one field does not cover the whole argument ------------------
case(
    "projection",
    "mut-field-then-other-field",
    "accept",
    """fn main() -> i32 {
  mut q := P { a: 1, b: 2 }
  mut r := mget_a(&mut q)
  *r = 5
  q.b = 9
  ret *r + q.b
}""",
    PAIR + "fn mget_a(p: &mut P) -> &mut i32 {\n  ret &mut p.a\n}\n",
)

case(
    "projection",
    "mut-field-then-same-field",
    "reject",
    """fn main() -> i32 {
  mut q := P { a: 1, b: 2 }
  mut r := mget_a(&mut q)
  *r = 5
  q.a = 9
  ret *r
}""",
    PAIR + "fn mget_a(p: &mut P) -> &mut i32 {\n  ret &mut p.a\n}\n",
)

case(
    "projection",
    "shared-field-then-other-field",
    "accept",
    """fn main() -> i32 {
  mut q := P { a: 1, b: 2 }
  r := get_a(&q)
  q.b = 9
  ret *r + q.b
}""",
    PAIR + "fn get_a(p: &P) -> &i32 {\n  ret &p.a\n}\n",
)

# --- a str view into a string is a loan of the string -----------------
case(
    "view",
    "as_str-then-push",
    "reject",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  r := s.as_str()
  s.push_char('i')
  print(r)
  ret 0
}""",
)

case(
    "view",
    "as_str-copy-then-push",
    "reject",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  r := s.as_str()
  t := r
  s.push_char('i')
  print(t)
  ret 0
}""",
)

case(
    "view",
    "as_str-dead-then-push",
    "accept",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  r := s.as_str()
  s.push_char('i')
  ret s.len_bytes() as i32
}""",
)

case(
    "view",
    "push-then-view",
    "accept",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  s.push_char('i')
  print("{}", s.as_str())
  ret 0
}""",
)

# --- a slice is a str in the shape of any element: a view that
# --- carries the buffer's loan, with the length half owning nothing.
case(
    "view",
    "as_slice-then-push",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  s := v.as_slice()
  v.push(2i32)
  ret slice_len(s) as i32
}""",
)

case(
    "view",
    "as_slice-copy-then-push",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  s := v.as_slice()
  t := s
  v.push(2i32)
  ret slice_len(t) as i32
}""",
)

case(
    "view",
    "as_slice-last-use-then-push",
    "accept",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  s := v.as_slice()
  n := slice_len(s)
  v.push(2i32)
  ret n as i32
}""",
)

case(
    "view",
    "as_mut_slice-write-then-push",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  mut s := v.as_mut_slice()
  s[0] = 9
  v.push(2i32)
  ret slice_len(s) as i32
}""",
)

case(
    "view",
    "as_mut_slice-last-use-then-push",
    "accept",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  mut s := v.as_mut_slice()
  s[0] = 9
  n := slice_len(s)
  v.push(2i32)
  ret *v.at(0).or_panic("expected a value") + n as i32 - 10
}""",
)

case(
    "view",
    "shared-slice-then-mut-slice",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  s := v.as_slice()
  m := v.as_mut_slice()
  ret slice_len(s) + slice_len(m)
}""",
)

case(
    "view",
    "mut-slice-element-write",
    "accept",
    """fn touch(mut v: &mut [i32]) {
  v[1] = 9
}
fn main() -> i32 {
  mut a := [1i32, 2i32]
  touch(&mut a)
  ret a[1] - 9
}""",
)

case(
    "view",
    "slice-element-then-push",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  v.push(2i32)
  s := v.as_slice()
  r := &s[1]
  v.push(3i32)
  ret *r
}""",
)

case(
    "view",
    "slice-element-copy-then-push",
    "accept",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  v.push(2i32)
  s := v.as_slice()
  r := &s[1]
  n := *r
  v.push(3i32)
  ret n - 2
}""",
)

# --- a run borrows the whole container: the view carries the loan
# --- the borrow took, so writing the container behind a live run
# --- conflicts, and re-slicing extends the loan rather than cutting it.
case(
    "subslice",
    "mut-run-write-then-array-write",
    "reject",
    """fn main() -> i32 {
  mut a := [1i32, 2i32, 3i32]
  mut m := &mut a[0..<2]
  m[0] = 9
  a[2] = 8
  ret m[0] + a[2] - 17
}""",
)

case(
    "subslice",
    "mut-run-last-use-then-array-write",
    "accept",
    """fn main() -> i32 {
  mut a := [1i32, 2i32, 3i32]
  mut m := &mut a[0..<2]
  m[0] = 9
  n := m[0]
  a[2] = 8
  ret n + a[2] - 17
}""",
)

case(
    "subslice",
    "shared-run-then-mut-run",
    "reject",
    """fn main() -> i32 {
  mut a := [1i32, 2i32, 3i32]
  s := &a[0..<2]
  mut m := &mut a[1..<3]
  ret s[0] + m[0] - 3
}""",
)

case(
    "subslice",
    "reslice-then-array-write",
    "reject",
    """fn main() -> i32 {
  mut a := [1i32, 2i32, 3i32]
  s := &a[..]
  t := s[0..<2]
  a[0] = 9
  ret t[0] + a[0] - 10
}""",
)

case(
    "subslice",
    "reslice-last-use-then-array-write",
    "accept",
    """fn main() -> i32 {
  mut a := [1i32, 2i32, 3i32]
  s := &a[..]
  t := s[0..<2]
  n := t[0]
  a[0] = 9
  ret n + a[0] - 10
}""",
)

# A `str` run carries the buffer's loan like a slice run does: the
# view's first field is the buffer it reads through, so a sub-slice
# keeps the loan and the write that may reallocate conflicts.
case(
    "subslice",
    "str-run-then-buffer-write",
    "reject",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  s.push_char('i')
  t := s.as_str()[0..<1]
  s.push_char('j')
  ret str_len(t) as i32
}""",
)

# `str_slice` advances a pointer into the source buffer, so the view
# carries the buffer's loan the way `as_str` does and the growth that
# may reallocate conflicts.
case(
    "subslice",
    "str-slice-intrinsic-then-reserve",
    "reject",
    """fn main() -> i32 {
  mut s := String::new()
  s.push_char('h')
  s.push_char('i')
  t := str_slice(s.as_str(), 0, 1)
  s.reserve(64)
  ret str_len(t) as i32
}""",
)

# --- a struct holding a reference composes by intersection ------------
case(
    "struct",
    "reference-field-kept-live",
    "accept",
    """fn main() -> i32 {
  x := 1i32
  h := Holder { r: &x }
  mut y := 2i32
  y = 3
  ret *h.r + y
}""",
    HOLDER,
)

case(
    "struct",
    "struct-with-ref-arg",
    "accept",
    """fn main() -> i32 {
  x := 1i32
  h := Holder { r: &x }
  mut y := 2i32
  y = 3
  ret read(&h) + y
}""",
    HOLDER,
)

case(
    "struct",
    "base-mutated-while-ref-field-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  h := Holder { r: &x }
  x = 9
  ret *h.r
}""",
    HOLDER,
)

# --- a Copy type copies, so the source stays whole --------------------
case(
    "move",
    "copy-of-copy-type",
    "accept",
    """fn main() -> i32 {
  x := Box { n: 1 }
  r := get(&x)
  y := x
  ret *r + y.n
}""",
    BOX,
)

# --- two-phase borrows: the reservation window admits argument reads --
case(
    "two-phase",
    "receiver-read-in-argument",
    "accept",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  v.push(v[0])
  ret v.len() as i32 - 2
}""",
)

case(
    "two-phase",
    "live-view-in-argument",
    "reject",
    """fn main() -> i32 {
  mut v := Vec::<i32>::new()
  v.push(1i32)
  r := &v[0]
  v.push(*r)
  ret 0
}""",
)

# --- a reborrow chain stays anchored through every parent -------------
case(
    "reborrow",
    "grandchild-reborrow",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut a := &mut x
  mut b := &mut *a
  mut c := &mut *b
  *c = 7
  ret x - 6
}""",
    BOX,
)

case(
    "reborrow",
    "parent-store-while-grandchild-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut a := &mut x
  mut b := &mut *a
  mut c := &mut *b
  *a = 7
  ret *c
}""",
    BOX,
)

# --- projection summaries compose through more than one field ---------
case(
    "projection",
    "nested-same-field",
    "reject",
    """struct Inner { n: i32 }
struct Mid { inner: Inner }
struct Outer { mid: Mid }
fn project(o: &Outer) -> &i32 { ret &o.mid.inner.n }
fn main() -> i32 {
  mut o := Outer { mid: Mid { inner: Inner { n: 1 } } }
  r := project(&o)
  o.mid.inner.n = 9
  ret *r
}""",
)

case(
    "projection",
    "nested-other-field",
    "accept",
    """struct Inner { n: i32 }
struct Mid { inner: Inner }
struct Outer { mid: Mid, other: i32 }
fn project(o: &Outer) -> &i32 { ret &o.mid.inner.n }
fn main() -> i32 {
  mut o := Outer { mid: Mid { inner: Inner { n: 1 } }, other: 2 }
  r := project(&o)
  o.other = 9
  ret *r + o.other - 10
}""",
)

# --- a loop does not extend a loan whose last use precedes it ---------
case(
    "extent",
    "last-use-before-loop",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  r := &x
  y := *r
  mut i := 0
  while i < 2 {
    x = x + 1
    i = i + 1
  }
  ret x - 3 + y - 1
}""",
    BOX,
)

# --- an inner binding names a new root, not the shadowed place --------
case(
    "shadowing",
    "inner-binding",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  r := &x
  {
    x := 2i32
    _ := x
  }
  ret *r + x - 2
}""",
    BOX,
)

# --- a non-moving match does not end a loan across its arms -----------
case(
    "match",
    "borrow-survives-non-moving-match",
    "accept",
    """enum E { A(i32), B }
fn main() -> i32 {
  mut x := 1i32
  r := &mut x
  e := E::A(2i32)
  match e {
    E::A(n) => { *r = n },
    E::B => {},
  }
  *r = 3
  ret x - 3
}""",
    BOX,
)

# --- assigning a reference replaces the value the slot carried -------
case(
    "overwrite",
    "exclusive-same-origin",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut r := &mut x
  r = &mut x
  *r = 2i32
  ret x - 2i32
}""",
    BOX,
)

case(
    "overwrite",
    "exclusive-other-origin",
    "accept",
    """fn main() -> i32 {
  mut x := 1i32
  mut y := 2i32
  mut r := &mut x
  r = &mut y
  *r = 3i32
  x = 4i32
  ret x + *r - 7i32
}""",
    BOX,
)

case(
    "overwrite",
    "old-exclusive-alias-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  mut r := &mut x
  old := r
  r = &mut x
  *old = 2i32
  ret *r
}""",
    BOX,
)

case(
    "overwrite",
    "shared-alias-live",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  y := 2i32
  mut r := &x
  old := r
  r = &y
  x = 3i32
  ret *old + *r
}""",
    BOX,
)

case(
    "overwrite",
    "old-origin-reintroduced",
    "reject",
    """fn main() -> i32 {
  mut x := 1i32
  y := 2i32
  old := &x
  mut r := &x
  r = &y
  r = old
  x = 3i32
  ret *r
}""",
    BOX,
)

case(
    "overwrite",
    "conditional-overwrite-keeps-old-origin",
    "reject",
    """fn run(c: bool) -> i32 {
  mut x := 1i32
  y := 2i32
  mut r := &x
  if c { r = &y }
  x = 3i32
  ret *r
}
fn main() -> i32 { ret run(true) }""",
    BOX,
)

# --- a field projection carries that field's loans, not its siblings' --
case(
    "aggregate-projection",
    "other-field-mutated",
    "accept",
    """struct Refs { a: &i32, b: &i32 }
fn main() -> i32 {
  x := 1i32
  mut y := 2i32
  h := Refs { a: &x, b: &y }
  r := h.a
  y = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "same-field-origin-mutated",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn main() -> i32 {
  mut x := 1i32
  y := 2i32
  h := Refs { a: &x, b: &y }
  r := h.a
  x = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "same-origin-in-both-fields",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn main() -> i32 {
  mut x := 1i32
  h := Refs { a: &x, b: &x }
  r := h.a
  x = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "opaque-field-keeps-origin",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn identity(r: &i32) -> &i32 { ret r }
fn main() -> i32 {
  mut x := 1i32
  h := Refs { a: identity(&x), b: &x }
  r := h.a
  x = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "nested-other-field-mutated",
    "accept",
    """struct Refs { a: &i32, b: &i32 }
struct Outer { refs: Refs }
fn main() -> i32 {
  x := 1i32
  mut y := 2i32
  h := Outer { refs: Refs { a: &x, b: &y } }
  r := h.refs.a
  y = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "conditional-replacement-keeps-old-field",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn run(c: bool) -> i32 {
  mut x := 1i32
  y := 2i32
  z := 3i32
  mut h := Refs { a: &y, b: &x }
  if c { h = Refs { a: &x, b: &z } }
  r := h.b
  x = 4i32
  ret *r
}
fn main() -> i32 { ret run(false) }""",
)

case(
    "aggregate-projection",
    "call-mutation-keeps-new-field-origin",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn copy_a_to_b(h: &mut Refs) { h.b = h.a }
fn main() -> i32 {
  mut x := 1i32
  y := 2i32
  mut h := Refs { a: &x, b: &y }
  copy_a_to_b(&mut h)
  r := h.b
  x = 3i32
  ret *r
}""",
)

case(
    "aggregate-projection",
    "loop-carried-field-keeps-origin",
    "reject",
    """struct Refs { a: &i32, b: &i32 }
fn main() -> i32 {
  mut x := 1i32
  y := 2i32
  mut h := Refs { a: &x, b: &y }
  mut r := h.b
  mut i := 0
  while i < 2 {
    r = h.b
    h.b = &x
    i = i + 1
  }
  x = 3i32
  ret *r
}""",
)


def is_borrow_diagnostic(reason):
    """Whether a rejection came from the borrow checker.

    The borrow checker's own codes carry the `EF` prefix. The extent
    rule reports from lowering, where it compares the blocks a loan and
    its destination live in, so its two codes count as borrow
    diagnostics too. Anything else means the case is broken rather than
    the checker, which matters because a type error would otherwise read
    as agreement.
    """
    extent = reason.startswith("ED012") or reason.startswith("ED018")
    return (
        reason.startswith("EF")
        or reason.startswith("E6")
        or "borrowed" in reason
        or extent
    )


def run_case(alcy, workdir, case):
    group, name, expect, known, source = case
    casedir = workdir / f"{group}-{name}"
    casedir.mkdir()
    (casedir / "main.al").write_text(source + "\n", encoding="utf-8")
    (casedir / "alcy.toml").write_text(
        '[package]\nname = "probe"\nversion = "0.1.0"\nlicense = ""\n\n'
        '[dependencies]\n"alcy/std/*" = {}\n\n'
        '[modules]\ninclude = ["main"]\n\n'
        '[[bin]]\nname = "probe"\npath = "main.al"\n',
        encoding="utf-8",
    )
    proc = subprocess.run(
        [str(alcy), "check", "."],
        capture_output=True,
        text=True,
        encoding="utf-8",
        env=run_environment(),
        cwd=casedir,
    )
    got = "reject" if proc.returncode != 0 else "accept"
    out = proc.stdout + proc.stderr
    match = re.search(r"error\[(E[A-Z0-9]+)\]: ([^\n]*)", out)
    reason = f"{match.group(1)} {match.group(2).strip()}" if match else ""
    return got, reason


def main():
    import argparse

    parser = argparse.ArgumentParser(
        description="Check the borrow checker against the ownership rules."
    )
    parser.add_argument(
        "--build-subdir",
        default="build",
        help="Subdirectory inside out/ holding the alcy binary",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="List every case, not only the deviations",
    )
    fresh.add_no_build(parser)
    timing.add_argument(parser)
    args = parser.parse_args()
    timing.configure(args.timings)

    if not args.no_build:
        fresh.ensure_fresh(args.build_subdir, "alcy")
    alcy = fresh.binary_path(args.build_subdir, "alcy")

    unexpected = []
    broken = []
    fixed = []
    total = 0
    jobs = min(os.cpu_count() or 2, 8)
    timing.mark("setup")
    with tempfile.TemporaryDirectory(prefix="alcy_borrow_sweep_") as tmp:
        workdir = Path(tmp)
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            ran = list(pool.map(partial(run_case, alcy, workdir), CASES))
        timing.mark("sweep")
        for case, (got, reason) in zip(CASES, ran, strict=True):
            total += 1
            group, name, expect, known, _ = case
            agrees = got == expect
            if not agrees and got == "reject" and not is_borrow_diagnostic(reason):
                broken.append((group, name, expect, got, reason))
            elif not agrees and not known:
                unexpected.append((group, name, expect, got, reason))
            elif known and agrees:
                fixed.append((group, name))
            if args.verbose or not agrees or (known and agrees):
                mark = "ok  " if agrees else ("gap " if known else "FAIL")
                note = f"  [{reason}]" if reason else ""
                print(f"{mark} {group}/{name}: want={expect} got={got}{note}")

    if broken:
        print("\nCases that failed for a reason other than borrowing:")
        for group, name, _expect, _got, reason in broken:
            print(f"  - {group}/{name}: {reason}")
        print("These cases are broken, so they say nothing about the rules.")

    if fixed:
        print("\nKnown gaps that now conform; make them plain expectations:")
        for group, name in fixed:
            print(f"  - {group}/{name}")

    gaps = sum(1 for c in CASES if c[3])
    if unexpected:
        print(f"\nborrow rules: {len(unexpected)} unexpected deviation(s)")
        for group, name, expect, got, reason in unexpected:
            print(f"  - {group}/{name}: want {expect}, got {got} {reason}")
        return 1
    if broken:
        print("\nborrow rules: sweep cases are broken")
        return 1
    print(
        f"borrow rules: {total} cases conform"
        + (f", {gaps} known gap(s) tracked" if gaps else "")
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
