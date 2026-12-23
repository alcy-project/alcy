// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "unicode/unicode.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "fpag/base/numeric.h"
#include "unicode/unicode_tables.h"

namespace unicode {

namespace {

u8 length_of_lead(u8 lead) {
  if (lead < 0x80) {
    return 1;
  }
  if ((lead & 0xE0) == 0xC0) {
    return 2;
  }
  if ((lead & 0xF0) == 0xE0) {
    return 3;
  }
  if ((lead & 0xF8) == 0xF0) {
    return 4;
  }
  return 0;
}

// The byte length of the error to skip past at `at`: the promised
// length of the sequence capped by the continuation bytes present,
// or one for a byte that opens nothing.
usize broken_length(std::string_view bytes, usize at) {
  const u8 lead = static_cast<u8>(bytes[at]);
  usize promise = length_of_lead(lead);
  if (promise == 0) {
    promise = 1;
  }
  if (promise == 1) {
    return 1;
  }
  usize run = 1;
  while (run < promise && at + run < bytes.size() &&
         (static_cast<u8>(bytes[at + run]) & 0xC0) == 0x80) {
    ++run;
  }
  return run;
}

}  // namespace

bool decode_scalar(std::string_view bytes, usize at, Scalar* out) {
  const u8 lead = static_cast<u8>(bytes[at]);
  if (lead < 0x80) {
    *out = Scalar{lead, 1};
    return true;
  }
  const usize length = length_of_lead(lead);
  if (length == 0 || at + length > bytes.size()) {
    return false;
  }
  u32 scalar = 0;
  // The lead byte's spare bits, with the continuation ranges checked
  // per byte: rejects overlong forms, surrogates, and scalars past
  // U+10FFFF.
  switch (length) {
    case 2: scalar = lead & 0x1F; break;
    case 3: scalar = lead & 0x0F; break;
    case 4:
    default: scalar = lead & 0x07; break;
  }
  for (usize i = 1; i < length; ++i) {
    const u8 c = static_cast<u8>(bytes[at + i]);
    if ((c & 0xC0) != 0x80) {
      return false;
    }
    scalar = (scalar << 6) | (c & 0x3F);
  }
  // Re-check the range constraints the way the UTF-8 well-formedness
  // tables do, against the decoded scalar.
  const u32 min_for_length =
      length == 2 ? 0x80 : (length == 3 ? 0x800 : 0x10000);
  if (scalar < min_for_length || scalar > 0x10FFFF) {
    return false;
  }
  if (scalar >= 0xD800 && scalar <= 0xDFFF) {
    return false;
  }
  out->value = scalar;
  out->length = length;
  return true;
}

Utf8Report validate_utf8(std::string_view bytes) {
  Utf8Report report;
  usize i = 0;
  usize written = 0;
  const usize size = bytes.size();
  const char* const data = bytes.data();
  while (i < size) {
    // Skip pure-ASCII stretches a word at a time; UTF-8 content is
    // the rare case and pays for the decode it needs.
    if (i + 8 <= size) {
      u64 word = 0;
      std::memcpy(&word, data + i, sizeof(word));
      if ((word & 0x8080808080808080ULL) == 0) {
        i += 8;
        continue;
      }
    }
    if ((static_cast<u8>(data[i]) & 0x80u) == 0) {
      ++i;
      continue;
    }
    Scalar scalar;
    if (decode_scalar(bytes, i, &scalar)) {
      i += scalar.length;
      continue;
    }
    const usize length = broken_length(bytes, i);
    ++report.total;
    if (written < Utf8Report::MAX_SPOTS) {
      report.spots[written] = InvalidUtf8{i, length};
      ++written;
    }
    i += length;
  }
  return report;
}

bool is_well_formed(std::string_view bytes) {
  Utf8Report report = validate_utf8(bytes);
  return report.total == 0;
}

bool is_xid_start(u32 scalar) {
  // ASCII subset of XID_Start: ASCII letters (the tables agree).
  if (scalar < 0x80) {
    const u32 folded = scalar | 0x20;
    return folded >= 'a' && folded <= 'z';
  }
  return detail::xid_start(scalar);
}
bool is_xid_continue(u32 scalar) {
  // ASCII subset of XID_Continue: letters, digits, underscore.
  if (scalar < 0x80) {
    const u32 folded = scalar | 0x20;
    return (folded >= 'a' && folded <= 'z') ||
           (scalar >= '0' && scalar <= '9') || scalar == '_';
  }
  return detail::xid_continue(scalar);
}

namespace {

// Hangul syllable (de)composition is algorithmic, so the tables stay
// free of the eleven-thousand-odd syllables.
constexpr u32 S_BASE = 0xAC00;
constexpr u32 L_BASE = 0x1100, V_BASE = 0x1161, T_BASE = 0x11A7;
constexpr u32 L_COUNT = 19, V_COUNT = 21, T_COUNT = 28;
constexpr u32 N_COUNT = V_COUNT * T_COUNT;
constexpr u32 S_COUNT = L_COUNT * N_COUNT;

bool is_hangul_l(u32 cp) {
  return cp >= L_BASE && cp < L_BASE + L_COUNT;
}
bool is_hangul_v(u32 cp) {
  return cp >= V_BASE && cp < V_BASE + V_COUNT;
}
bool is_hangul_t(u32 cp) {
  return cp > T_BASE && cp < T_BASE + T_COUNT;
}
bool is_hangul_lv(u32 cp) {
  return cp >= S_BASE && cp < S_BASE + S_COUNT && (cp - S_BASE) % T_COUNT == 0;
}

void decompose_canonical(u32 cp, std::vector<u32>& out) {
  if (cp >= S_BASE && cp < S_BASE + S_COUNT) {
    const u32 s_index = cp - S_BASE;
    out.push_back(L_BASE + s_index / N_COUNT);
    out.push_back(V_BASE + (s_index % N_COUNT) / T_COUNT);
    const u32 t_index = s_index % T_COUNT;
    if (t_index != 0) {
      out.push_back(T_BASE + t_index);
    }
    return;
  }
  u32 buf[2];
  const usize n = detail::canonical_decompose(cp, buf);
  if (n == 0) {
    out.push_back(cp);
    return;
  }
  for (usize i = 0; i < n; ++i) {
    decompose_canonical(buf[i], out);
  }
}

void encode_scalar(u32 cp, std::string* out) {
  if (cp < 0x80) {
    out->push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

// The composition of a Hangul pair, or 0 when the pair is not one the
// algorithm produces.
u32 compose_hangul(u32 starter, u32 cp) {
  if (is_hangul_l(starter) && is_hangul_v(cp)) {
    return S_BASE + ((starter - L_BASE) * V_COUNT + (cp - V_BASE)) * T_COUNT;
  }
  if (is_hangul_lv(starter) && is_hangul_t(cp)) {
    return starter + (cp - T_BASE);
  }
  return 0;
}

}  // namespace

std::string nfc(std::string_view utf8) {
  std::vector<u32> decomposed;
  decomposed.reserve(utf8.size() + 8);
  usize i = 0;
  while (i < utf8.size()) {
    Scalar scalar;
    if (!decode_scalar(utf8, i, &scalar)) {
      // nfc() requires well-formed UTF-8; a caller that passes it
      // something else gets replacement characters rather than a crash.
      decomposed.push_back(0xFFFD);
      ++i;
      continue;
    }
    decompose_canonical(scalar.value, decomposed);
    i += scalar.length;
  }

  // Canonical ordering: within each run of non-starters, stable-sort by
  // combining class. Starters (ccc == 0) delimit the runs.
  const usize n = decomposed.size();
  usize run = 0;
  while (run < n) {
    if (detail::canonical_combining_class(decomposed[run]) == 0) {
      ++run;
      continue;
    }
    usize end = run;
    while (end < n && detail::canonical_combining_class(decomposed[end]) != 0) {
      ++end;
    }
    std::stable_sort(decomposed.begin() + static_cast<isize>(run),
                     decomposed.begin() + static_cast<isize>(end),
                     [](u32 a, u32 b) {
                       return detail::canonical_combining_class(a) <
                              detail::canonical_combining_class(b);
                     });
    run = end;
  }

  std::vector<u32> composed;
  composed.reserve(n + 8);
  bool have_starter = false;
  usize starter_at = 0;
  u8 max_ccc = 0;
  for (const u32 cp : decomposed) {
    const u8 ccc = detail::canonical_combining_class(cp);
    if (have_starter) {
      const u32 starter = composed[starter_at];
      // An intervening scalar blocks composition iff its class is at
      // least the scalar's; after canonical ordering that is any
      // intervening scalar whose class equals this one, or any starter.
      const bool blocked = max_ccc != 0 && max_ccc >= ccc;
      u32 out_cp = 0;
      bool composed_ok = false;
      if (!blocked) {
        const u32 hangul = compose_hangul(starter, cp);
        if (hangul != 0) {
          out_cp = hangul;
          composed_ok = true;
        } else {
          composed_ok = detail::compose_pair(starter, cp, &out_cp);
        }
      }
      if (composed_ok) {
        composed[starter_at] = out_cp;
        continue;
      }
    }
    if (ccc == 0) {
      starter_at = composed.size();
      have_starter = true;
      max_ccc = 0;
    } else if (!have_starter) {
      // Leading combining marks: no starter to compose with.
    } else {
      max_ccc = ccc > max_ccc ? ccc : max_ccc;
    }
    composed.push_back(cp);
  }

  std::string out;
  out.reserve(utf8.size());
  for (const u32 cp : composed) {
    encode_scalar(cp, &out);
  }
  return out;
}

}  // namespace unicode
