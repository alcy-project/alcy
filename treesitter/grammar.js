/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

// The Alcy grammar for tree-sitter.
//
// The normative grammar is docs/spec/grammar.ebnf, and this file follows it
// production for production. What EBNF cannot say lives in
// docs/spec/grammar.md, and every such rule that the tree has to agree with
// is called out in a comment below.

// Binding power of each expression level, lowest first. The chain mirrors
// grammar.ebnf: a range sits below the logical operators, a cast above `**`,
// and a postfix operator above everything unary.
const PREC = {
  OR: 1,
  AND: 2,
  COMPARISON: 3,
  BIT_OR: 4,
  BIT_XOR: 5,
  BIT_AND: 6,
  SHIFT: 7,
  ADD: 8,
  MUL: 9,
  POW: 10,
  CAST: 11,
  UNARY: 12,
  POSTFIX: 14,
};

const DIGIT = /[0-9]/;
const HEX_DIGIT = /[0-9a-fA-F]/;
const DECIMAL_DIGIT = /[0-9_]/;
// A suffix starts at the first letter or underscore run, and an unknown one
// passes through to be rejected later, as it does in the lexer.
const SUFFIX = /[A-Za-z_][A-Za-z0-9_]*/;

module.exports = grammar({
  name: 'alcy',

  extras: $ => [
    // The compiler drops a byte order mark at the very start of a source
    // and refuses one anywhere else (grammar.md, "Lexical notes"). The
    // editor grammar takes it anywhere rather than growing a scanner for
    // the first three bytes, which keeps the two agreeing on every file
    // the compiler accepts.
    /\uFEFF/,
    /\s/,
    $.line_comment,
    $.block_comment,
    $.doc_comment,
  ],

  // `_block_lbrace` is the opening brace of a block whose header it belongs
  // to, which the scanner produces only when the brace stays on the header
  // line (grammar.md, "Block openers stay on their header line"). The
  // scanner is asked for it before any other token, so in a header position
  // it wins over the plain `{` a struct literal would use, which is what
  // keeps `if c { }` a block rather than a struct literal on `c`. A block
  // used as an expression in its own right has no header, so it takes a
  // plain `{` and `{ ... }` on a line of its own is a block-valued
  // statement.
  //
  // `_newline` is the `;` the lexer inserts at the end of a line
  // (grammar.md, "Newlines are significant"). The scanner produces it only
  // where a statement can end, so the "may this line end a statement" half
  // of the rule is carried by where the token appears in this grammar and
  // the "does the next token continue it" half by the scanner.
  //
  // `block_comment` is external because block comments nest, which no
  // regular expression can express.
  //
  // `_error_sentinel` is never produced; it exists so the scanner is never
  // running with no legal token to return.
  externals: $ => [
    $._block_lbrace,
    $._newline,
    $.block_comment,
    $._error_sentinel,
    $._cond_pattern_paren,
  ],

  word: $ => $.identifier,

  // A statement is a declaration, an assignment, or an expression, and which
  // one it is turns on a `:=` or an `=` further along the line than the
  // first token. The compiler decides the same way, by looking ahead at
  // bracket depth zero; here both readings are explored and the one that
  // finishes is the one that survives.
  conflicts: $ => [
    [$.tuple_variant_pattern, $.path_expression],
    [$.unit_variant_pattern, $.path_expression],
    [$.literal_pattern, $._primary_expression],
    [$.negative_literal_pattern, $._literal],
    // `a < b` is a comparison and `a<b>` is a path with type arguments, and
    // the `<` alone cannot say which. Whichever reading reaches its `>` (or
    // reaches the end of the expression without one) is the one kept.
    [$.path],
    // Likewise `..` opens a range around an operand rather than continuing
    // an expression that already ended, and only the range reaches the
    // token after it.
    [$._expression, $.range_expression],
    // An `if` reads a newline before its `else` as part of itself rather
    // than as the end of the statement it is in.
    [$.if_expression],
    // An attribute's arguments read as `allow`'s or as a `when`
    // expression: both may open with a string. Only the allow reading
    // survives the `reason = ` or the comma a rule list carries, and
    // the compiler decides between the attribute names anyway.
    [$._allow_args, $._when_primary],
    // `(` opens a pattern and a closure parameter alike, and `mut` does
    // not settle it: the `->` after the `)` is what tells them apart.
    [$._primary_pattern, $.closure_parameter],
    [$.mut_identifier_pattern, $.closure_parameter],
    [$.closure_parameter, $._path_segment],
    // `[a, b]` is an array and the capture list of `[a, b] (p) -> body`;
    // the `(` after the `]` is what tells them apart, and `self` in
    // either position reads as a path segment or a capture until then.
    [$.capture, $._path_segment],
    // A `;` or newline after a bodyless item can end the item or stand
    // as the separator between items; both readings survive.
    [$.use_item],
    // The same terminator question for a use statement in a block; both
    // readings survive.
    [$.use_statement],
    [$.intrinsic_fn_item],
    [$.extern_fn_item],
    [$.spec_method],
    // `(A, B)` is a tuple type and the parameter list of `(A, B) -> R`;
    // the `->` after the `)` is what tells them apart.
    [$.tuple_type, $.function_parameters],
    // `name: ..` is a variadic parameter and `name: T` a regular one; the
    // token after the `:` is what tells them apart, so both readings of a
    // lone identifier are explored until then.
    [$.identifier_pattern, $.variadic_parameter, $._path_segment],
    // A primitive spelling is the type in type position and the name
    // everywhere else; the position settles it, the way the compiler's
    // parser reads the spelling twice.
    [$.primitive_type, $.primitive_type_word],
    [$.str_type, $.primitive_type_word],
    [$.char_type, $.primitive_type_word],
    [$.rune_type, $.primitive_type_word],
    // A marker spelling opens either the parameter or branch it marks or
    // names it, and the tokens after the word say which.
    [$.item_marker_word, $.parameter],
    [$.item_marker_word, $.if_expression],
    [$.item_marker_word, $.for_expression],
  ],

  supertypes: $ => [
    $._expression,
    $._type,
    $._pattern,
    $._literal,
  ],

  rules: {
    // A stray `;` between items is a no-op (grammar.md).
    source_file: $ => itemList($, $._item),

    // Attributes ------------------------------------------------------------

    // The six attributes may lead an item or field and repeat; the closed set is
    // `#[when(EXPR)]`, which gates an item on the build context,
    // `#[repr(C)]`, which fixes a struct's layout to the platform's C,
    // `#[layout(...)]`, which names layout settings,
    // `#[inline(always|hint|never)]`, which hints at inlining,
    // `#[allow("rule", reason = "...")]`, which sets lint rules to the
    // allow level for the item, and
    // `#[test]`, which marks a function a test (grammar.ebnf,
    // `attribute`). Word-like parts read as identifiers so the rest of
    // the language keeps its words, and the parser validates the
    // argument the way it validates an extern convention. `#[test]` takes
    // no argument.
    attribute: $ => seq(
      '#',
      '[',
      field('name', $._name),
      optional(seq(
        '(',
        choice(
          $._when_expr,
          // The repr argument is the one letter `C`.
          $._repr_argument,
          $._layout_args,
          $._inline_arg,
          $._allow_args,
        ),
        ')',
      )),
      ']',
    ),

    _inline_arg: $ => choice('always', 'hint', 'never'),

    // Rule-id strings first, then the one named argument. The
    // compiler refuses an unknown key and an absent or blank reason;
    // the grammar reads the shape. The named argument outbids the
    // `when` expression's bare identifier, which `reason` would
    // otherwise satisfy and end.
    _allow_args: $ => seq(
      $.string,
      repeat(seq(',', choice(
        $.string,
        prec(2, seq('reason', '=', $.string)),
      ))),
      optional(','),
    ),

    layout_setting: $ => seq(
      field('key', $._name),
      '=',
      field('value', $.integer),
    ),

    _layout_args: $ => seq(
      $.layout_setting,
      repeat(seq(',', $.layout_setting)),
    ),

    _when_expr: $ => prec.left(PREC.OR, seq($._when_and, repeat(seq('||', $._when_and)))),

    _when_and: $ => prec.left(PREC.AND, seq($._when_cmp, repeat(seq('&&', $._when_cmp)))),

    // A comparison binds one pair at most.
    _when_cmp: $ => seq($._when_unary, optional(seq(choice('==', '!='), $._when_unary))),

    _when_unary: $ => choice(seq('!', $._when_unary), $._when_primary),

    _when_primary: $ => choice(
      seq('(', $._when_expr, ')'),
      $.string,
      $.integer,
      $.boolean,
      prec(1, $._name),
      $._target_key,
      // `target.has("avx2")`: the one descriptor key that takes an
      // argument, the CPU feature a string names.
      seq($._target_key, '(', $.string, ')'),
    ),

    _repr_argument: $ => $._name,

    _target_key: $ => seq(
      field('descriptor', $._name),
      '.',
      field('key', $._name),
    ),

    // Items ----------------------------------------------------------------

    _item: $ => choice(
      seq(
        repeat($.attribute),
        choice(
          $.function_item,
          $.intrinsic_fn_item,
          $.extern_item,
          $.struct_item,
          $.enum_item,
          $.impl_item,
          $.spec_item,
          $.static_item,
          $.const_item,
          $.use_item,
        ),
      ),
      // The compiler opens a group only after an attribute, so a bare
      // brace is a parse error there. Require at least one attribute to
      // keep the editor's tree in step with it.
      seq(repeat1($.attribute), $.conditional_group_item),
    ),

    visibility: _ => 'pub',

    // `unsafe` marks an operation, so it is read only where a function
    // declares one (ffi.md, "Unsafe (Bootstrap)"), and `comp` marks a free
    // function whose calls happen during compilation (comp.md,
    // "Functions"). The two markers do not combine yet, so at most one
    // is read.
    // An `extern "C" fn` is a definition with the platform C ABI for
    // callers outside the language (ffi.md, "External functions"); the
    // convention is part of the spelling and the parser checks it like
    // any other convention.
    function_item: $ => seq(
      optional(field('visibility', $.visibility)),
      optional(choice('unsafe', 'comp')),
      optional(seq('extern', field('convention', $.string))),
      'fn',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(field('return_type', $.return_type)),
      field('body', $.block),
    ),

    // A signature without a body, ended by a newline or a `;`
    // (items.md, "Intrinsic declarations"). The precondition-carrying
    // intrinsics say `unsafe`.
    intrinsic_fn_item: $ => seq(
      optional(field('visibility', $.visibility)),
      optional('unsafe'),
      'intrinsic',
      'fn',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(field('return_type', $.return_type)),
      optional($._terminator),
    ),

    // `extern "C" { ... }` declares bodyless functions whose names are
    // the symbols the linker resolves (ffi.md, "External functions").
    // The convention is part of the declaration and only "C" is
    // defined; a grammar without a checker reads any string the same way.
    extern_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'extern',
      field('convention', $.string),
      $._block_lbrace,
      itemList($, $.extern_fn_item),
      '}',
    ),

    // A declaration, not a definition: no `pub` or `unsafe` marker of
    // its own, and the signature ends at a newline or a `;`.
    extern_fn_item: $ => seq(
      'fn',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(field('return_type', $.return_type)),
      optional($._terminator),
    ),

    struct_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'struct',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      $._block_lbrace,
      // A struct with no fields is valid, like an empty block.
      optional(sepByTrailing($.field_declaration, ',')),
      '}',
    ),

    field_declaration: $ => seq(
      repeat($.attribute),
      optional(field('visibility', $.visibility)),
      field('name', $._name),
      ':',
      field('type', $._type),
    ),

    enum_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'enum',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      $._block_lbrace,
      // An enum with no variants is valid, like an empty block.
      optional(sepByTrailing($.enum_variant, ',')),
      '}',
    ),

    // Unit and tuple variants only; a struct variant is deferred.
    enum_variant: $ => seq(
      field('name', $._name),
      optional(seq('(', optional(sepByTrailing($._type, ',')), ')')),
    ),

    // `impl S for T` names the spec first and the target second; without
    // `for` the block is inherent and `type` is the only type. The
    // `unsafe` before `impl` is the implementor's opt-in a spec that
    // owes the soundness contract demands.
    impl_item: $ => seq(
      optional(field('visibility', $.visibility)),
      optional('unsafe'),
      'impl',
      optional(field('type_parameters', $.type_parameters)),
      optional(seq(field('spec', $._type), 'for')),
      field('type', $._type),
      $._block_lbrace,
      itemList($, $._impl_member),
      '}',
    ),

    // A gate leads an impl member the same way it leads a free item.
    _impl_member: $ => seq(
      repeat($.attribute),
      choice($.function_item, $.const_item),
    ),

    // A path after `:` names a super-spec: every implementation of this
    // spec then also requires an implementation of the super for the
    // same target (grammar.ebnf, `spec_item`).
    spec_item: $ => seq(
      optional(field('visibility', $.visibility)),
      // The `unsafe` before `spec` owes every implementation the
      // soundness contract the signatures cannot state: it accepts
      // only `unsafe impl`. An intrinsic spec is compiler-owned and
      // written `intrinsic spec`; the checker refuses `unsafe` there,
      // where nothing could implement it.
      optional('unsafe'),
      optional('intrinsic'),
      'spec',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      optional(seq(':', field('super', $.path_type))),
      $._block_lbrace,
      itemList($, $.spec_method),
      '}',
    ),

    // Signatures only: a body here is an error, and every implementation
    // supplies each declared method. An `unsafe` method hands its callers
    // an opt-in the way an `unsafe fn` does, and its spec accepts only
    // an `unsafe impl`.
    spec_method: $ => seq(
      optional(field('visibility', $.visibility)),
      optional('unsafe'),
      'fn',
      field('name', $._name),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(field('return_type', $.return_type)),
      optional($._terminator),
    ),

    static_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'static',
      field('name', $._name),
      ':',
      field('type', $._type),
      ':=',
      field('value', $._expression),
    ),

    const_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'const',
      field('name', $._name),
      ':',
      field('type', $._type),
      ':=',
      field('value', $._expression),
    ),

    use_item: $ => seq(
      optional(field('visibility', $.visibility)),
      'use',
      field('path', $.path),
      optional(seq('as', field('alias', $._name))),
      optional($._terminator),
    ),

    // A `#[when(...)]` gate followed by a brace groups items without
    // making a scope: the compiler splices them into the module's own
    // list. The group can hold any item, including another group.
    conditional_group_item: $ => seq(
      $._block_lbrace,
      itemList($, $._item),
      '}',
    ),

    return_type: $ => seq('->', field('type', $._type)),

    type_parameters: $ => seq(
      '<',
      sepByTrailing($.type_parameter, ','),
      '>',
    ),

    // An annotation names the kind at the declaration: `N: usize` is a
    // value rather than a type (grammar.ebnf, `type_param`). A `+`
    // joins further bounds onto the first annotation, so
    // `T: Display + PartialEq` names two of them (types.md, "Bounds
    // over specs"). A `=` names the default a use that spells no
    // argument instantiates (types.md, "Defaults"); it is trailing,
    // which the parser enforces the same way it enforces the list's
    // commas.
    type_parameter: $ => seq(
      field('name', $._name),
      optional(seq(
        ':',
        field('type', $._type),
        repeat(seq('+', field('type', $._type))),
      )),
      optional(seq('=', field('default', $._type))),
    ),

    parameters: $ => seq(
      '(',
      optional(choice(
        // A variadic parameter must be last and takes no trailing comma,
        // so it is spelled outside the regular list.
        seq($.parameter, repeat(seq(',', $.parameter)), ',', $.variadic_parameter),
        $.variadic_parameter,
        sepByTrailing($.parameter, ','),
      )),
      ')',
    ),

    // `comp` marks a compile-time parameter; plain functions use the same
    // shape without it (comp.md).
    parameter: $ => seq(
      optional(field('comp', 'comp')),
      field('pattern', $._pattern),
      ':',
      field('type', $._type),
    ),

    // `args: ..` collects untyped arguments; `args: T..` collects
    // arguments that must all have type T. Only a plain name may bind
    // them, and only a compiler-expanded or comp function may declare
    // one. The precedence matches `identifier_pattern` so the `:` after
    // a lone name stays a conflict rather than being resolved before the
    // token that follows it is read.
    variadic_parameter: $ => prec(1, seq(
      optional(field('comp', 'comp')),
      field('name', $._name),
      ':',
      choice(
        '..',
        seq(field('element', $._type), '..'),
      ),
    )),

    // Types ----------------------------------------------------------------

    _type: $ => choice(
      $.primitive_type,
      $.unit_type,
      $.never_type,
      $.str_type,
      $.char_type,
      $.rune_type,
      $.tuple_type,
      $.paren_type,
      $.function_type,
      $.owning_function_type,
      $.extern_function_type,
      $.array_type,
      $.slice_type,
      $.reference_type,
      $.raw_ptr_type,
      $.path_type,
    ),

    // The primitive type spellings are contextual words: a type in
    // type position, and a name like any other everywhere else (the
    // compiler reserves them as type names at semantics, not syntax).
    // Keyword extraction turns each word into a token the identifier
    // rule never produces, so the name positions list them through
    // `primitive_type_word`.
    primitive_type: _ => choice(
      'i8', 'i16', 'i32', 'i64', 'i128', 'isize',
      'u8', 'u16', 'u32', 'u64', 'u128', 'usize',
      'f32', 'f64', 'bool',
    ),

    primitive_type_word: _ => choice(
      'i8', 'i16', 'i32', 'i64', 'i128', 'isize',
      'u8', 'u16', 'u32', 'u64', 'u128', 'usize',
      'f32', 'f64', 'bool', 'str', 'char', 'rune',
    ),

    // The item markers are contextual words the same way: each marks the
    // item, parameter, or branch that follows it, and reads as a name
    // like any other everywhere else. The compiler's parser reads the
    // spelling in the position that gives the word its meaning, and so
    // does this one.
    item_marker_word: _ => choice(
      'asm', 'comp', 'intrinsic', 'spec',
    ),

    // A name in a position that reads one: an identifier, one of the
    // primitive spellings, or one of the item markers. `self` is not
    // one - it is the receiver, and the rules that read it name it
    // beside the name.
    _name: $ => choice($.identifier, $.primitive_type_word, $.item_marker_word),

    unit_type: _ => seq('(', ')'),

    never_type: _ => '!',

    str_type: _ => 'str',

    char_type: _ => 'char',

    rune_type: _ => 'rune',

    tuple_type: $ => seq(
      '(',
      $._type,
      ',',
      // The comma is what makes the parens a tuple, so `(A,)` is a
      // one-element tuple while `(A)` is `A`; the types after the first
      // comma are optional. Right-associative: a further comma binds to
      // the type that follows it, so this prefix is shared with a
      // function's parameters and a variant's fields until the `)` (or
      // the `->`) says which one it is.
      optional(seq($._type, repeat(prec.right(seq(',', $._type))),
                  optional(','))),
      ')',
    ),

    // A single type in parens is that type; the arrow after the `)` is
    // what makes it a function type instead (grammar.ebnf, "Types").
    paren_type: $ => seq('(', $._type, ')'),

    // `(A, B) -> R`; `()` and `(A)` are the no- and one-parameter
    // spellings (grammar.ebnf, "Types").
    function_type: $ => seq(
      field('parameters', $.function_parameters),
      '->',
      field('return', $._type),
    ),

    // `fn(A, B) -> R`: the owning spelling of the same signature
    // ; the parameter list mirrors the structural one.
    owning_function_type: $ => seq(
      'fn',
      field('parameters', $.function_parameters),
      '->',
      field('return', $._type),
    ),

    // `extern "C" fn(A, B) -> R`: the C function pointer type
    // (ffi.md, "External functions"); the convention is part of the
    // spelling and the parser checks it like any other convention.
    extern_function_type: $ => seq(
      'extern',
      field('convention', $.string),
      'fn',
      field('parameters', $.function_parameters),
      '->',
      field('return', $._type),
    ),

    function_parameters: $ => seq(
      '(',
      optional(sepByTrailing($._type, ',')),
      ')',
    ),

    // A length is a literal or a path to a `const` integer value
    // (types.md;).
    array_type: $ => seq(
      '[',
      field('element', $._type),
      ';',
      field('length', choice($.integer, $.path)),
      ']',
    ),

    slice_type: $ => seq(
      '[',
      field('element', $._type),
      ']',
    ),

    reference_type: $ => seq(
      '&',
      optional('mut'),
      field('type', $._type),
    ),

    // A raw pointer is thin and Copy, outside the region system
    // (ffi.md). The outer star is shared and a `mut` after the pair
    // binds to the inner one, which is what `*(*mut T)` says spelled
    // out; a type position has no power, so the `**` pair is two stars.
    raw_ptr_type: $ => seq(
      '*',
      optional('mut'),
      field('type', $._type),
    ),

    path_type: $ => field('path', $.path),

    // A closing `>>` splits into two `>` (grammar.md, "Types"). The lexer
    // gets that for free: a shift operator is not a valid token inside a
    // type argument list, so only `>` is ever considered there. An
    // argument may also be a value: the declaration's parameter kind
    // decides, and an integer literal (optionally signed) reads as one
    // (grammar.ebnf, `type_arg`).
    type_arguments: $ => seq(
      '<',
      sepByTrailing(choice($._type, seq(optional('-'), $.integer)), ','),
      '>',
    ),

    // Patterns -------------------------------------------------------------

    // `parse_pattern` is a run of primary patterns separated by `|`, and
    // everything else binds tighter than that run. So `&` takes a primary
    // pattern, while a field or a tuple-variant element takes a whole one.
    _pattern: $ => choice(
      $._primary_pattern,
      $.or_pattern,
    ),

    _primary_pattern: $ => choice(
      $.wildcard_pattern,
      $.mut_identifier_pattern,
      $.identifier_pattern,
      $.literal_pattern,
      $.range_pattern,
      $.negative_literal_pattern,
      $.tuple_pattern,
      $.tuple_variant_pattern,
      $.struct_pattern,
      $.unit_variant_pattern,
      $.reference_pattern,
    ),

    wildcard_pattern: _ => '_',

    // `mut self` receivers spell the name with the module keyword, so a
    // receiver is accepted here like an identifier. `self` binds tighter
    // than a path segment would, because a receiver never carries one: a
    // lone `self` is the receiver, and `self::member` is still a path.
    mut_identifier_pattern: $ => seq(
      'mut',
      field('name', choice($._name, alias('self', $.self))),
    ),

    identifier_pattern: $ => prec(1, field('name', choice($._name, alias('self', $.self)))),

    literal_pattern: $ => $._literal,

    // A character range in a match arm. Bare `..` is not a pattern.
    range_pattern: $ => prec(1, seq(
      field('start', $.char),
      choice('..=', '..<'),
      field('end', $.char),
    )),

    // A `-` binds only to an integer or float literal, so `x - 1` never
    // parses as a pattern (grammar.md, "Patterns").
    negative_literal_pattern: $ => seq(
      '-',
      choice($.integer, $.float),
    ),

    tuple_pattern: $ => seq(
      '(',
      choice(
        $._pattern,
        // `(c,)` destructures into one element, and `(c)` is the same
        // pattern without the separator.
        seq(
          $._pattern,
          ',',
          optional(sepByTrailing($._pattern, ',')),
          optional(','),
        ),
      ),
      ')',
    ),

    // A bare path names a unit variant. The compiler decides between this
    // and `identifier_pattern` on the leading character of a lone segment;
    // here a single identifier is always a binding, which is the common
    // case and the one a query cares about.
    unit_variant_pattern: $ => field('path', $.path),

    tuple_variant_pattern: $ => seq(
      field('path', $.path),
      '(',
      optional(sepByTrailing($._pattern, ',')),
      ')',
    ),

    struct_pattern: $ => seq(
      field('path', $.path),
      '{',
      sepByTrailing($.field_pattern, ','),
      '}',
    ),

    // `Foo { x }` binds the field to a variable of the same name.
    field_pattern: $ => choice(
      seq(field('name', $._name), ':', field('pattern', $._pattern)),
      field('name', $._name),
    ),

    reference_pattern: $ => seq(
      '&',
      optional('mut'),
      field('pattern', $._primary_pattern),
    ),

    or_pattern: $ => seq(
      field('alternative', $._primary_pattern),
      repeat1(seq('|', field('alternative', $._primary_pattern))),
    ),

    // Expressions ----------------------------------------------------------

    _expression: $ => choice(
      $.range_expression,
      $._operand,
    ),

    // A range that names an end says how it is bound, so only `..=` and
    // `..<` may be followed by one, and a bare `..` names an unbounded end
    // (grammar.md, "Lexical notes"). Splitting the rule in two is what
    // keeps `1..2` out while `..<2` and `1..` still read as ranges.
    //
    // A range sits below every binary operator and is never one of their
    // operands, which is why its endpoints are `_operand` rather than an
    // `_expression`: `a || b .. c` is `(a || b) .. c`.
    range_expression: $ => choice(
      seq(
        optional(field('start', $._operand)),
        field('operator', '..'),
      ),
      seq(
        optional(field('start', $._operand)),
        field('operator', choice('..=', '..<')),
        field('end', $._operand),
      ),
    ),

    // Everything a binary operator takes as an operand, and therefore
    // everything except a range. One rule for the whole spine, with the
    // binding power carried per operator, is what keeps `a + b * c` from
    // parsing both ways.
    _operand: $ => choice(
      $.binary_expression,
      $.comparison_expression,
      $.cast_expression,
      $._unary_expression,
    ),

    // A cast takes a unary expression and so takes everything a unary
    // expression bottoms out at, which is the postfix chain: `f() as T`
    // casts the call, not nothing.
    _unary_expression: $ => choice(
      $.unary_expression,
      $.borrow_expression,
      $.deref_expression,
      $._postfix_expression,
    ),

    _postfix_expression: $ => choice(
      $._primary_expression,
      $.call_expression,
      $.method_call_expression,
      $.field_expression,
      $.index_expression,
      $.try_expression,
    ),

    binary_expression: $ => choice(
      ...[
        [PREC.OR, '||'],
        [PREC.AND, '&&'],
        [PREC.BIT_OR, '|'],
        [PREC.BIT_XOR, '^'],
        [PREC.BIT_AND, '&'],
        [PREC.SHIFT, choice('<<', '>>')],
        [PREC.ADD, choice('+', '-')],
        [PREC.MUL, choice('*', '/', '%')],
      ].map(([precedence, operator]) => prec.left(
        precedence,
        seq(
          field('left', $._operand),
          field('operator', operator),
          field('right', $._operand),
        ),
      )),
      // `**` is right-associative: `a ** b ** c` is `a ** (b ** c)`.
      prec.right(PREC.POW, seq(
        field('left', $._operand),
        field('operator', alias($._pow_operator, '**')),
        field('right', $._operand),
      )),
    ),

    // The power operator is two stars with the second one immediate
    // rather than a `**` token. A state that expects an operand has no
    // power, so `**p` and `**T` read as a pair of stars there, while
    // `a * *b` stays a multiplication of a dereference and `a **b` is
    // the power (grammar.md, "Expressions"). The alias keeps `**` a
    // single operator node, the way every other binary operator is.
    _pow_operator: $ => seq('*', token.immediate('*')),

    comparison_expression: $ => prec.left(PREC.COMPARISON, seq(
      field('left', $._operand),
      field('operator', choice('==', '!=', '>', '<', '>=', '<=')),
      field('right', $._operand),
    )),

    // A chain of casts reads left to right, the way each `as` names the
    // type the next one starts from.
    cast_expression: $ => prec.left(PREC.CAST, seq(
      field('value', choice($._unary_expression, $.cast_expression)),
      'as',
      field('type', $._type),
    )),

    unary_expression: $ => prec.left(PREC.UNARY, seq(
      field('operator', choice('-', '!', '~')),
      field('argument', $._unary_expression),
    )),

    borrow_expression: $ => prec.left(PREC.UNARY, seq(
      '&',
      optional('mut'),
      field('value', $._unary_expression),
    )),

    deref_expression: $ => prec.left(PREC.UNARY, seq(
      '*',
      field('value', $._unary_expression),
    )),

    call_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('function', postfixOperand($)),
      field('arguments', $.arguments),
    )),

    // A method that declares its own type parameters takes explicit type
    // arguments after its name (`w.map::<i32>(f)`), which is the turbofish
    // a call carries, attached to the name instead of the path
    // (grammar.ebnf, `turbofish`).
    method_call_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('object', postfixOperand($)),
      '.',
      field('name', $._name),
      optional(seq('::', field('type_arguments', $.type_arguments))),
      field('arguments', $.arguments),
    )),

    // A `.` names a field by identifier or a tuple element by number.
    field_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('object', postfixOperand($)),
      '.',
      field('field', choice($._name, $.integer)),
    )),

    index_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('object', postfixOperand($)),
      '[',
      field('index', $._expression),
      ']',
    )),

    try_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('value', postfixOperand($)),
      '?',
    )),

    arguments: $ => seq(
      '(',
      optional(sepByTrailing($._expression, ',')),
      ')',
    ),

    _primary_expression: $ => choice(
      $._literal,
      $.path_expression,
      $.struct_expression,
      $.unit_expression,
      $.tuple_expression,
      $.array_expression,
      $.repeat_expression,
      $.parenthesized_expression,
      $.closure_expression,
      $.block_expression,
      $.comp_block,
      $.unsafe_block,
      $.if_expression,
      $.match_expression,
      $.loop_expression,
      $.while_expression,
      $.for_expression,
      $.return_expression,
      $.break_expression,
      $.continue_expression,
      $.asm_expression,
    ),

    path_expression: $ => field('path', $.path),

    // A brace after a path continues the expression rather than ending the
    // statement it sits in, so this binds like the postfix operators it sits
    // among. Without that, `p := Point { x: 1 }` reads as a declaration of
    // `p` followed by a block-valued statement.
    struct_expression: $ => prec.left(PREC.POSTFIX, seq(
      field('path', $.path),
      '{',
      optional(sepByTrailing($.field_initializer, ',')),
      // `..base` move-update.
      optional(seq('..', field('base', $._expression))),
      '}',
    )),

    field_initializer: $ => seq(
      field('name', $._name),
      ':',
      field('value', $._expression),
    ),

    unit_expression: _ => seq('(', ')'),

    // The leading `(` is shared with `parenthesized_expression`, so the
    // tuple's comma is what decides between them.
    tuple_expression: $ => seq(
      '(',
      $._expression,
      // A tuple of one is written with its separator: `(n,)`.
      ',',
      optional(sepByTrailing($._expression, ',')),
      optional(','),
      ')',
    ),

    array_expression: $ => seq(
      '[',
      sepByTrailing($._expression, ','),
      ']',
    ),

    // The repeat count takes the same length grammar as the array
    // type: a literal or a path to a `const` integer value.
    repeat_expression: $ => seq(
      '[',
      field('value', $._expression),
      ';',
      field('length', choice($.integer, $.path)),
      ']',
    ),

    // Parentheses lift the ban a condition or a range end places on a
    // struct literal (grammar.md, "Expressions").
    parenthesized_expression: $ => seq('(', $._expression, ')'),

    // A closure is an anonymous function: `(params) -> body`, with an
    // optional capture list naming the locals it sees. A bare parameter
    // list captures nothing, and `[]` says the same thing explicitly
    // (grammar.ebnf, "Expressions"). `mut` and `_` mirror declaration
    // patterns, and a parameter's type is optional.
    closure_expression: $ => seq(
      optional($.capture_list),
      field('parameters', $.closure_parameters),
      '->',
      field('body', $._expression),
    ),

    capture_list: $ => seq(
      '[',
      optional(sepByTrailing($.capture, ',')),
      ']',
    ),

    // One capture and how the closure takes it: a bare name takes the
    // value (a move, or a copy for a Copy type), `&name` borrows
    // shared, and `&mut name` borrows exclusively (grammar.ebnf,
    // "Expressions").
    capture: $ => seq(
      optional(seq('&', optional('mut'))),
      field('name', choice($._name, alias('self', $.self))),
    ),

    closure_parameters: $ => seq(
      '(',
      optional(sepByTrailing($.closure_parameter, ',')),
      ')',
    ),

    closure_parameter: $ => seq(
      optional(field('mut', 'mut')),
      field('name', choice($._name, $.wildcard_pattern)),
      optional(seq(':', field('type', $._type))),
    ),

    // A block that is an expression in its own right has no header to stay
    // on, so its brace is an ordinary one: `{ ... }` on a line of its own is
    // a block-valued statement. Every block that *does* have a header takes
    // `_block_lbrace` instead.
    block_expression: $ => seq('{', optional(blockBody($)), '}'),

    // The precedence settles a `comp` followed by a brace as this block
    // rather than a name the marker spelling also reads as: the spelling
    // marks the block, the way the compiler reads it. A marker spelling
    // before anything else still reads as a name, so `comp := 1` and a
    // `comp` that stands alone stay names.
    comp_block: $ => prec(1, seq('comp', $.block)),

    // `unsafe { ... }` carries the opt-in for the operations inside and its
    // value is the block's (ffi.md, "Unsafe (Bootstrap)").
    unsafe_block: $ => seq('unsafe', $.block),

    // Right-associative so that `ret (a)` reads the parenthesized
    // expression as the returned value rather than as a bare `ret`
    // followed by something the statement cannot start with.
    return_expression: $ => prec.right(seq(
      'ret',
      optional(field('value', $._expression)),
    )),

    break_expression: _ => 'break',

    continue_expression: _ => 'continue',

    // An inline asm expression: `asm("template", in("r") x, inout("r") y,
    // out("r"), clobber("r", "memory"))`. The compiler checks the
    // operands against the instruction set; the tree records their
    // shape (grammar.ebnf, "asm_expr"). `asm` is not an expression on its
    // own and carries no operand-less form beyond `asm("nop")`. The
    // precedence settles `asm(` as this expression rather than a call of
    // a name the marker spelling also reads as: the spelling marks the
    // expression, and a call of an asm-named value has no spelling.
    asm_expression: $ => prec(1, seq(
      'asm',
      '(',
      field('template', $.string),
      optional(','),
      optional(sepByTrailing($.asm_operand, ',')),
      ')',
    )),

    asm_operand: $ => choice(
      $.asm_input,
      $.asm_output,
      $.asm_inout,
      $.asm_clobbers,
    ),

    asm_input: $ => seq(
      'in',
      '(',
      field('register', $.string),
      ')',
      field('value', $._expression),
    ),

    asm_output: $ => seq(
      'out',
      '(',
      field('register', $.string),
      ')',
    ),

    asm_inout: $ => seq(
      'inout',
      '(',
      field('register', $.string),
      ')',
      field('value', $._expression),
    ),

    asm_clobbers: $ => seq(
      'clobber',
      '(',
      $.string,
      repeat(seq(',', $.string)),
      ')',
    ),

    // The `{` of `if`, `while`, `match`, and `else` stays on the header
    // line, which is what `_block_lbrace` enforces. A newline between the
    // consequence and its `else` is written out here rather than suppressed
    // by the scanner: telling a keyword from an identifier that starts the
    // same way means reading ahead, and the scanner has no way to put back
    // what it read.
    if_expression: $ => seq(
      // `comp if` marks a branch the compiler selects during evaluation
      // (comp.md). Only `if` and `for` take the marker; a `comp` before
      // anything else opens a comp block.
      optional(field('comp', 'comp')),
      'if',
      field('condition', $._condition),
      field('consequence', $.block),
      optional(seq(
        optional($._newline),
        'else',
        field('alternative', choice($.block, $.if_expression)),
      )),
    ),

    while_expression: $ => seq(
      'while',
      field('condition', $._condition),
      field('body', $.block),
    ),

    loop_expression: $ => seq('loop', field('body', $.block)),

    // A `for` head never reads a struct literal or a block as a range end,
    // so `for i in 0.. { }` is the open range and the loop body.
    for_expression: $ => seq(
      optional(field('comp', 'comp')),
      'for',
      field('pattern', $._pattern),
      'in',
      field('iterator', $._expression),
      field('body', $.block),
    ),

    match_expression: $ => seq(
      'match',
      field('scrutinee', $._expression),
      $._block_lbrace,
      itemList($, $.match_arm, $._arm_separator),
      '}',
    ),

    match_arm: $ => seq(
      field('pattern', $._pattern),
      optional(seq('if', field('guard', $._expression))),
      '=>',
      field('value', $._expression),
    ),

    // `if cond block` or `if pattern := expr block`; `while` mirrors it.
    _condition: $ => choice(
      $.declaration_condition,
      $._expression,
    ),

    // A pattern binding's own `(` is the same token a parenthesized
    // expression opens with, and the token after the matching `)` -
    // `:=` or anything else - is what says which reading it is. The
    // scanner reads ahead and produces `_cond_pattern_paren` for the
    // `(` of a pattern binding, so the expression reading never starts
    // and a plain parenthesized condition keeps its block: with both
    // readings alive the brace the block needs is a token only one of
    // them can ask the scanner for.
    //
    // A struct pattern's `{` is the same fork one token further in: it
    // opens the field list here, and a block when the condition is an
    // expression. The scanner settles this one the other way round,
    // declining the block's brace when the matching `}` is followed by
    // `:=`, so the pattern reading outlives the token.
    declaration_condition: $ => choice(
      seq(
        field('pattern', alias($.cond_tuple_pattern, $.tuple_pattern)),
        ':=',
        field('value', $._expression),
      ),
      seq(
        field('pattern', $._condition_pattern),
        ':=',
        field('value', $._expression),
      ),
    ),

    // The `(` of a condition's tuple pattern binding, which the scanner
    // produces only when the matching `)` is followed by `:=`.
    cond_tuple_pattern: $ => seq(
      $._cond_pattern_paren,
      choice(
        $._pattern,
        seq(
          $._pattern,
          ',',
          optional(sepByTrailing($._pattern, ',')),
          optional(','),
        ),
      ),
      ')',
    ),

    // The pattern a condition may open with when the fork above is
    // settled by the scanner rather than by the first token: everything
    // a pattern can be except one that starts with a plain `(`. Once the
    // reading is committed the inside is the ordinary pattern grammar,
    // where a `(` is no longer ambiguous. A leading `{` is a struct
    // pattern's, which the scanner has already told from a block's. The
    // aliases keep the node names the queries and the corpus read.
    _condition_pattern: $ => choice(
      $._condition_primary,
      $._condition_or_pattern,
    ),

    _condition_primary: $ => choice(
      $.wildcard_pattern,
      $.mut_identifier_pattern,
      $.identifier_pattern,
      $.literal_pattern,
      $.range_pattern,
      $.negative_literal_pattern,
      $.tuple_variant_pattern,
      $.struct_pattern,
      $.unit_variant_pattern,
      $._condition_reference_pattern,
    ),

    _condition_reference_pattern: $ =>
        alias($._cond_reference_pattern, $.reference_pattern),

    _cond_reference_pattern: $ => seq(
      '&',
      optional('mut'),
      field('pattern', $._condition_primary),
    ),

    _condition_or_pattern: $ => alias($._cond_or_pattern, $.or_pattern),

    _cond_or_pattern: $ => seq(
      field('alternative', $._condition_primary),
      repeat1(seq('|', field('alternative', $._primary_pattern))),
    ),

    // Statements and blocks ------------------------------------------------

    block: $ => seq(
      $._block_lbrace,
      optional(blockBody($)),
      '}',
    ),

    _statement: $ => choice(
      $.use_statement,
      $.declaration_statement,
      $.assignment_statement,
      $.expression_statement,
    ),

    // A block-scoped use: the item form without the `pub` and the item
    // attributes no block binding can carry (modules.md).
    use_statement: $ => seq(
      'use',
      field('path', $.path),
      optional(seq('as', field('alias', $._name))),
      optional($._terminator),
    ),

    // `const` is the one decl-level modifier, and its initializer is a
    // compile-time value (comp.md, "Syntax"). `mut` in declaration
    // position folds into the pattern.
    declaration_statement: $ => seq(
      optional(field('const', 'const')),
      field('pattern', $._pattern),
      optional(seq(':', field('type', $._type))),
      ':=',
      field('value', $._expression),
    ),

    // The parser reads the left side as an ordinary expression and leaves
    // the question of whether it names a place to the checker, so the
    // grammar does not restrict it either.
    assignment_statement: $ => seq(
      field('left', $._expression),
      field('operator', choice(
        '=', '+=', '-=', '*=', '/=', '%=', '**=', '&=', '|=', '^=', '<<=', '>>=',
      )),
      field('right', $._expression),
    ),

    // A block's last expression is its value rather than a statement, and
    // both readings parse, so the statement is the one that loses.
    expression_statement: $ => prec.dynamic(-1, seq(
      field('expression', $._expression),
      $._terminator,
    )),

    // A statement ends at a `;` or at the newline the lexer inserts. A
    // `match` arm accepts a run of `,` and `;` as its separator.
    _terminator: $ => choice(';', $._newline),
    _arm_separator: $ => choice(',', ';', $._newline),

    // Paths ----------------------------------------------------------------

    // `Name<T>` puts its type arguments straight after a segment and
    // `Name::<T>::member` after a `::`, which is the same thing with the
    // turbofish spelled out. Either may follow any segment, and either may
    // be followed by more segments (parser.cc, "parse_path").
    path: $ => seq(
      field('segment', $._path_segment),
      optional(field('type_arguments', $.type_arguments)),
      repeat(seq('::', choice(
        seq(
          field('segment', $._path_segment),
          optional(field('type_arguments', $.type_arguments)),
        ),
        field('type_arguments', $.type_arguments),
      ))),
    ),

    _path_segment: $ => choice(
      alias('package', $.package),
      alias('self', $.self),
      alias('Self', $.self_type),
      $._name,
    ),

    // Literals -------------------------------------------------------------

    // `_` alone is the wildcard token and `_foo` is an identifier, which
    // is the same split the lexer makes: a leading underscore starts an
    // identifier unless nothing follows it. Alcy identifiers are XID
    // (UAX #31, Unicode 18.0.0) with the zero-width joiners excluded;
    // XID_Continue covers the underscore and ASCII digits, so the rule
    // below is the lexer's rule, with one known divergence: the lexer
    // rejects U+200C and U+200D outright, and the grammar does not
    // (tree-sitter's regex engine has no set subtraction). A stray
    // joiner parses as one identifier here and errors in the compiler.
    identifier: _ => /\p{XID_Start}[\p{XID_Continue}]*|_[\p{XID_Continue}]+/,

    _literal: $ => choice(
      $.integer,
      $.float,
      $.string,
      $.char,
      $.boolean,
    ),

    boolean: _ => choice('true', 'false'),

    // A `.` starts a fraction only when it is not the start of `..`, which
    // is what keeps `1..<2` a range and not a float. The fraction needs a
    // digit after the `.` for the same reason: `1..` must not reach for the
    // second `.`.
    integer: _ => token(choice(
      seq(/0[bB]/, repeat1(choice(/[01]/, '_')), optional(SUFFIX)),
      seq(/0[oO]/, repeat1(choice(/[0-7]/, '_')), optional(SUFFIX)),
      seq(/0[xX]/, repeat1(choice(HEX_DIGIT, '_')), optional(SUFFIX)),
      seq(
        repeat1(DECIMAL_DIGIT),
        optional(choice(
          seq('.', repeat1(DECIMAL_DIGIT)),
          seq(/[eE]/, optional(/[+-]/), repeat1(DECIMAL_DIGIT)),
        )),
        optional(SUFFIX),
      ),
    )),

    float: _ => token(seq(
      repeat1(DECIMAL_DIGIT),
      '.',
      repeat1(DECIMAL_DIGIT),
      optional(seq(/[eE]/, optional(/[+-]/), repeat1(DECIMAL_DIGIT))),
      optional(SUFFIX),
    )),

    string: $ => token(seq(
      '"',
      repeat(choice(
        /[^"\\\n]/,
        seq('\\', choice(
          /[ntr\\"']/,
          '0',
          seq('u', '{', repeat1(HEX_DIGIT), '}'),
        )),
      )),
      '"',
    )),

    char: $ => token(seq(
      "'",
      choice(
        /[^'\\\n]/,
        seq('\\', choice(/[ntr\\"']/, '0', seq('u', '{', repeat1(HEX_DIGIT), '}'))),
      ),
      "'",
    )),

    // Comments -------------------------------------------------------------

    line_comment: _ => token(seq('//', /[^\n]*/)),

    // `///` attaches to the following item. It is an extra, so it lands in
    // the tree as a sibling of what it documents rather than as a field of
    // it, which is all a query needs to colour it.
    doc_comment: _ => token(prec(1, seq('///', /[^\n]*/))),
  },
});

// A separator-separated list with an optional trailing separator.
function sepByTrailing(rule, separator) {
  return seq(rule, repeat(seq(separator, rule)), optional(separator));
}

// The statements of a block and the value it evaluates to. Spelled by a
// function rather than a hidden rule because it can match nothing at all, and
// tree-sitter has no rule that does.
function blockBody($) {
  return seq(
    itemList($, $._statement),
    // A block's value is its last expression, and `{}` evaluates to `()`.
    optional(field('value', $._expression)),
  );
}

// A list whose entries are separated by a token that may also appear in a
// run of its own. A separator standing where an entry goes is a no-op, which
// is what makes a stray one legal: `entry | separator`, repeated.
function itemList($, entry, separator) {
  const gap = separator === undefined ? $._terminator : separator;
  return repeat(choice(entry, gap));
}

// Every postfix operator's left operand.
function postfixOperand($) {
  return choice(
    $._primary_expression,
    $.call_expression,
    $.method_call_expression,
    $.field_expression,
    $.index_expression,
    $.try_expression,
  );
}
