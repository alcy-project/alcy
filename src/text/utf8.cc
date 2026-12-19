// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "text/utf8.h"

#include <algorithm>
#include <string_view>

namespace text {

namespace {

bool continuation(u8 byte) {
  return (byte & 0xC0) == 0x80;
}

bool in_range(u32 scalar, u32 begin, u32 end) {
  return begin <= scalar && scalar <= end;
}

}  // namespace

Utf8Scalar decode_utf8(std::string_view bytes, usize offset) {
  if (offset >= bytes.size()) {
    return {};
  }
  const u8 first = static_cast<u8>(bytes[offset]);
  if (first < 0x80) {
    return {first, 1, true};
  }
  u32 value = 0;
  u32 minimum = 0;
  u8 length = 0;
  if ((first & 0xE0) == 0xC0) {
    value = first & 0x1F;
    minimum = 0x80;
    length = 2;
  } else if ((first & 0xF0) == 0xE0) {
    value = first & 0x0F;
    minimum = 0x800;
    length = 3;
  } else if ((first & 0xF8) == 0xF0) {
    value = first & 0x07;
    minimum = 0x10000;
    length = 4;
  } else {
    return {first, 1, false};
  }
  if (offset + length > bytes.size()) {
    return {first, 1, false};
  }
  for (u8 i = 1; i < length; ++i) {
    const u8 next = static_cast<u8>(bytes[offset + i]);
    if (!continuation(next)) {
      return {first, 1, false};
    }
    value = (value << 6) | (next & 0x3F);
  }
  if (value < minimum || value > 0x10FFFF || in_range(value, 0xD800, 0xDFFF)) {
    return {first, 1, false};
  }
  return {value, length, true};
}

u32 scalar_column(std::string_view bytes,
                  usize begin,
                  usize end,
                  u32 initial_column) {
  u32 column = initial_column;
  for (usize at = begin; at < end && at < bytes.size();) {
    const Utf8Scalar scalar = decode_utf8(bytes, at);
    at += scalar.length;
    ++column;
  }
  return column;
}

u32 scalar_display_width(u32 scalar) {
  // Printable ASCII is width one and is what source text overwhelmingly
  // holds, so one range check answers before the zero-width tables run.
  if (scalar >= 0x20 && scalar < 0x7F) {
    return 1;
  }
  if (scalar < 0x20 || in_range(scalar, 0x7F, 0x9F) || scalar == 0x200D ||
      in_range(scalar, 0x0300, 0x036F) || in_range(scalar, 0x0483, 0x0489) ||
      in_range(scalar, 0x0591, 0x05BD) || scalar == 0x05BF ||
      in_range(scalar, 0x0610, 0x061A) || in_range(scalar, 0x064B, 0x065F) ||
      scalar == 0x0670 || in_range(scalar, 0x06D6, 0x06DC) ||
      in_range(scalar, 0x06DF, 0x06E4) || in_range(scalar, 0x06E7, 0x06E8) ||
      in_range(scalar, 0x06EA, 0x06ED) || in_range(scalar, 0x0711, 0x0711) ||
      in_range(scalar, 0x0730, 0x074A) || in_range(scalar, 0x07A6, 0x07B0) ||
      in_range(scalar, 0x07EB, 0x07F3) || in_range(scalar, 0x0816, 0x0819) ||
      in_range(scalar, 0x081B, 0x0823) || in_range(scalar, 0x0825, 0x0827) ||
      in_range(scalar, 0x0829, 0x082D) || in_range(scalar, 0x0859, 0x085B) ||
      in_range(scalar, 0x08D4, 0x08E1) || in_range(scalar, 0x08E3, 0x0902) ||
      in_range(scalar, 0x093A, 0x093A) || scalar == 0x093C ||
      in_range(scalar, 0x0941, 0x0948) || scalar == 0x094D ||
      in_range(scalar, 0x0951, 0x0957) || in_range(scalar, 0x0962, 0x0963) ||
      in_range(scalar, 0x0981, 0x0981) || scalar == 0x09BC ||
      in_range(scalar, 0x09C1, 0x09C4) || scalar == 0x09CD ||
      in_range(scalar, 0x09E2, 0x09E3) || in_range(scalar, 0x0A01, 0x0A02) ||
      scalar == 0x0A3C || in_range(scalar, 0x0A41, 0x0A42) ||
      in_range(scalar, 0x0A47, 0x0A48) || in_range(scalar, 0x0A4B, 0x0A4D) ||
      in_range(scalar, 0x0A51, 0x0A51) || in_range(scalar, 0x0A70, 0x0A71) ||
      in_range(scalar, 0x0A75, 0x0A75) || in_range(scalar, 0x0ABC, 0x0ABC) ||
      in_range(scalar, 0x0AC1, 0x0AC8) || scalar == 0x0ACD ||
      in_range(scalar, 0x0AE2, 0x0AE3) || in_range(scalar, 0x0B01, 0x0B01) ||
      scalar == 0x0B3C || in_range(scalar, 0x0B41, 0x0B44) ||
      scalar == 0x0B4D || in_range(scalar, 0x0B56, 0x0B56) ||
      in_range(scalar, 0x0B62, 0x0B63) || in_range(scalar, 0x0B82, 0x0B82) ||
      scalar == 0x0BC0 || in_range(scalar, 0x0BCD, 0x0BCD) ||
      scalar == 0x0C00 || in_range(scalar, 0x0C04, 0x0C04) ||
      in_range(scalar, 0x0C3E, 0x0C40) || in_range(scalar, 0x0C46, 0x0C48) ||
      in_range(scalar, 0x0C4A, 0x0C4D) || in_range(scalar, 0x0C55, 0x0C56) ||
      scalar == 0x0CBC || in_range(scalar, 0x0CBF, 0x0CBF) ||
      scalar == 0x0CC6 || in_range(scalar, 0x0CCC, 0x0CCD) ||
      in_range(scalar, 0x0CE2, 0x0CE3) || in_range(scalar, 0x0D01, 0x0D01) ||
      in_range(scalar, 0x0D41, 0x0D44) || scalar == 0x0D4D ||
      in_range(scalar, 0x0D62, 0x0D63) || scalar == 0x0DCA ||
      in_range(scalar, 0x0DD2, 0x0DD6) || scalar == 0x0E31 ||
      in_range(scalar, 0x0E34, 0x0E3A) || in_range(scalar, 0x0E47, 0x0E4E) ||
      scalar == 0x0EB1 || in_range(scalar, 0x0EB4, 0x0EBC) ||
      in_range(scalar, 0x0EC8, 0x0ECD) || in_range(scalar, 0x0F18, 0x0F19) ||
      scalar == 0x0F35 || scalar == 0x0F37 || scalar == 0x0F39 ||
      in_range(scalar, 0x0F71, 0x0F7E) || in_range(scalar, 0x0F80, 0x0F84) ||
      in_range(scalar, 0x0F86, 0x0F87) || in_range(scalar, 0x0F8D, 0x0F97) ||
      in_range(scalar, 0x0F99, 0x0FBC) || scalar == 0x0FC6 ||
      in_range(scalar, 0x102D, 0x1030) || in_range(scalar, 0x1032, 0x1037) ||
      in_range(scalar, 0x1039, 0x103A) || in_range(scalar, 0x103D, 0x103E) ||
      in_range(scalar, 0x1058, 0x1059) || in_range(scalar, 0x105E, 0x1060) ||
      in_range(scalar, 0x1071, 0x1074) || scalar == 0x1082 ||
      in_range(scalar, 0x1085, 0x1086) || scalar == 0x108D ||
      scalar == 0x109D || in_range(scalar, 0x135D, 0x135F) ||
      in_range(scalar, 0x1712, 0x1714) || in_range(scalar, 0x1732, 0x1734) ||
      in_range(scalar, 0x1752, 0x1753) || in_range(scalar, 0x1772, 0x1773) ||
      in_range(scalar, 0x17B4, 0x17B5) || in_range(scalar, 0x17B7, 0x17BD) ||
      scalar == 0x17C6 || in_range(scalar, 0x17C9, 0x17D3) ||
      scalar == 0x17DD || in_range(scalar, 0x180B, 0x180E) ||
      scalar == 0x1885 || in_range(scalar, 0x1886, 0x1886) ||
      scalar == 0x18A9 || in_range(scalar, 0x1920, 0x1922) ||
      in_range(scalar, 0x1927, 0x1928) || in_range(scalar, 0x1932, 0x1932) ||
      in_range(scalar, 0x1939, 0x193B) || in_range(scalar, 0x1A17, 0x1A18) ||
      in_range(scalar, 0x1A1B, 0x1A1B) || in_range(scalar, 0x1A56, 0x1A56) ||
      in_range(scalar, 0x1A58, 0x1A5E) || in_range(scalar, 0x1A60, 0x1A60) ||
      scalar == 0x1A62 || in_range(scalar, 0x1A65, 0x1A6C) ||
      in_range(scalar, 0x1A73, 0x1A7C) || scalar == 0x1A7F ||
      in_range(scalar, 0x1AB0, 0x1AFF) || in_range(scalar, 0x1B00, 0x1B03) ||
      in_range(scalar, 0x1B04, 0x1B04) || in_range(scalar, 0x1B34, 0x1B34) ||
      in_range(scalar, 0x1B36, 0x1B3A) || in_range(scalar, 0x1B3C, 0x1B3C) ||
      scalar == 0x1B42 || in_range(scalar, 0x1B6B, 0x1B73) ||
      in_range(scalar, 0x1B80, 0x1B81) || in_range(scalar, 0x1BA2, 0x1BA5) ||
      in_range(scalar, 0x1BA8, 0x1BA9) || in_range(scalar, 0x1BAB, 0x1BAD) ||
      in_range(scalar, 0x1BE6, 0x1BE6) || scalar == 0x1BE7 ||
      in_range(scalar, 0x1BE8, 0x1BE9) || scalar == 0x1BED ||
      in_range(scalar, 0x1BEF, 0x1BF1) || in_range(scalar, 0x1C2C, 0x1C33) ||
      in_range(scalar, 0x1C36, 0x1C37) || in_range(scalar, 0x1CD0, 0x1CD2) ||
      in_range(scalar, 0x1CD4, 0x1CE0) || in_range(scalar, 0x1CE2, 0x1CE8) ||
      scalar == 0x1CED || in_range(scalar, 0x1CF4, 0x1CF4) ||
      in_range(scalar, 0x1CF8, 0x1CF9) || in_range(scalar, 0x1DC0, 0x1DFF) ||
      in_range(scalar, 0x20D0, 0x20FF) || in_range(scalar, 0x2CEF, 0x2CF1) ||
      scalar == 0x2D7F || in_range(scalar, 0x2DE0, 0x2DFF) ||
      in_range(scalar, 0x302A, 0x302F) || in_range(scalar, 0x3099, 0x309A) ||
      in_range(scalar, 0xA66F, 0xA672) || in_range(scalar, 0xA674, 0xA67D) ||
      in_range(scalar, 0xA69E, 0xA69F) || in_range(scalar, 0xA6F0, 0xA6F1) ||
      in_range(scalar, 0xA802, 0xA802) || scalar == 0xA806 ||
      scalar == 0xA80B || in_range(scalar, 0xA825, 0xA826) ||
      scalar == 0xA827 || in_range(scalar, 0xA880, 0xA881) ||
      in_range(scalar, 0xA8B4, 0xA8C4) || scalar == 0xA8E5 ||
      in_range(scalar, 0xA8E6, 0xA8EF) || scalar == 0xA8FF ||
      in_range(scalar, 0xA926, 0xA92D) || in_range(scalar, 0xA947, 0xA951) ||
      in_range(scalar, 0xA980, 0xA982) || scalar == 0xA9B3 ||
      in_range(scalar, 0xA9B6, 0xA9B9) || scalar == 0xA9BC ||
      in_range(scalar, 0xA9E5, 0xA9E5) || scalar == 0xAA29 ||
      in_range(scalar, 0xAA2A, 0xAA2E) || scalar == 0xAA31 ||
      in_range(scalar, 0xAA32, 0xAA32) || in_range(scalar, 0xAA35, 0xAA36) ||
      scalar == 0xAA43 || scalar == 0xAA4C ||
      in_range(scalar, 0xAA7C, 0xAA7C) || scalar == 0xAAB0 ||
      in_range(scalar, 0xAAB2, 0xAAB4) || in_range(scalar, 0xAAB7, 0xAAB8) ||
      in_range(scalar, 0xAABE, 0xAABF) || scalar == 0xAAC1 ||
      in_range(scalar, 0xAAEC, 0xAAED) || scalar == 0xAAF6 ||
      in_range(scalar, 0xABE5, 0xABE5) || scalar == 0xABE8 ||
      scalar == 0xABED || in_range(scalar, 0xFB1E, 0xFB1E) ||
      in_range(scalar, 0xFE00, 0xFE0F) || in_range(scalar, 0xFE20, 0xFE2F) ||
      in_range(scalar, 0x101FD, 0x101FD) ||
      in_range(scalar, 0x102E0, 0x102E0) ||
      in_range(scalar, 0x10376, 0x1037A) ||
      in_range(scalar, 0x10A01, 0x10A03) ||
      in_range(scalar, 0x10A05, 0x10A06) ||
      in_range(scalar, 0x10A0C, 0x10A0F) ||
      in_range(scalar, 0x10A38, 0x10A3A) || scalar == 0x10A3F ||
      in_range(scalar, 0x10AE5, 0x10AE6) ||
      in_range(scalar, 0x10D24, 0x10D27) ||
      in_range(scalar, 0x10EAB, 0x10EAC) ||
      in_range(scalar, 0x10F46, 0x10F50) || scalar == 0x11001 ||
      in_range(scalar, 0x11038, 0x11046) ||
      in_range(scalar, 0x1107F, 0x11081) ||
      in_range(scalar, 0x110B3, 0x110B6) ||
      in_range(scalar, 0x110B9, 0x110BA) ||
      in_range(scalar, 0x11100, 0x11102) ||
      in_range(scalar, 0x11127, 0x1112B) ||
      in_range(scalar, 0x1112D, 0x11134) || scalar == 0x11173 ||
      in_range(scalar, 0x11180, 0x11181) ||
      in_range(scalar, 0x111B6, 0x111BE) ||
      in_range(scalar, 0x111C9, 0x111CC) ||
      in_range(scalar, 0x1122F, 0x11231) || scalar == 0x11234 ||
      in_range(scalar, 0x11236, 0x11237) || scalar == 0x1123E ||
      in_range(scalar, 0x112DF, 0x112DF) ||
      in_range(scalar, 0x112E3, 0x112EA) ||
      in_range(scalar, 0x11300, 0x11301) ||
      in_range(scalar, 0x1133B, 0x1133C) || scalar == 0x11340 ||
      in_range(scalar, 0x11366, 0x1136C) ||
      in_range(scalar, 0x11370, 0x11374) ||
      in_range(scalar, 0x11438, 0x1143F) ||
      in_range(scalar, 0x11442, 0x11444) || scalar == 0x11446 ||
      in_range(scalar, 0x1145E, 0x1145E) ||
      in_range(scalar, 0x114B3, 0x114B8) || scalar == 0x114BA ||
      in_range(scalar, 0x114BF, 0x114C0) ||
      in_range(scalar, 0x114C2, 0x114C3) ||
      in_range(scalar, 0x115B2, 0x115B5) ||
      in_range(scalar, 0x115BC, 0x115BD) || scalar == 0x115BF ||
      in_range(scalar, 0x115DC, 0x115DD) ||
      in_range(scalar, 0x11633, 0x1163A) || scalar == 0x1163D ||
      in_range(scalar, 0x1163F, 0x11640) || scalar == 0x116AB ||
      in_range(scalar, 0x116AD, 0x116AD) ||
      in_range(scalar, 0x116B0, 0x116B5) || scalar == 0x116B7 ||
      in_range(scalar, 0x1171D, 0x1171F) ||
      in_range(scalar, 0x11722, 0x11725) ||
      in_range(scalar, 0x11727, 0x1172B) ||
      in_range(scalar, 0x1182F, 0x11837) || scalar == 0x11839 ||
      in_range(scalar, 0x1193B, 0x1193C) || scalar == 0x1193E ||
      scalar == 0x11943 || in_range(scalar, 0x119D4, 0x119D7) ||
      in_range(scalar, 0x119DA, 0x119DB) || scalar == 0x119E0 ||
      in_range(scalar, 0x11A01, 0x11A0A) ||
      in_range(scalar, 0x11A33, 0x11A38) ||
      in_range(scalar, 0x11A3B, 0x11A3E) || scalar == 0x11A47 ||
      in_range(scalar, 0x11A51, 0x11A56) ||
      in_range(scalar, 0x11A59, 0x11A5B) ||
      in_range(scalar, 0x11A8A, 0x11A96) ||
      in_range(scalar, 0x11A98, 0x11A99) ||
      in_range(scalar, 0x11C30, 0x11C36) ||
      in_range(scalar, 0x11C38, 0x11C3D) ||
      in_range(scalar, 0x11C3F, 0x11C3F) ||
      in_range(scalar, 0x11C92, 0x11CA7) ||
      in_range(scalar, 0x11CAA, 0x11CB0) ||
      in_range(scalar, 0x11CB2, 0x11CB3) ||
      in_range(scalar, 0x11CB5, 0x11CB6) ||
      in_range(scalar, 0x11D31, 0x11D36) || scalar == 0x11D3A ||
      in_range(scalar, 0x11D3C, 0x11D3D) ||
      in_range(scalar, 0x11D3F, 0x11D45) || scalar == 0x11D47 ||
      in_range(scalar, 0x11D90, 0x11D91) || scalar == 0x11D95 ||
      scalar == 0x11D97 || in_range(scalar, 0x11EF3, 0x11EF4) ||
      in_range(scalar, 0x13430, 0x13438) ||
      in_range(scalar, 0x16AF0, 0x16AF4) ||
      in_range(scalar, 0x16B30, 0x16B36) ||
      in_range(scalar, 0x16F4F, 0x16F4F) ||
      in_range(scalar, 0x16F8F, 0x16F92) ||
      in_range(scalar, 0x16FE4, 0x16FE4) ||
      in_range(scalar, 0x1BC9D, 0x1BC9E) ||
      in_range(scalar, 0x1D167, 0x1D169) ||
      in_range(scalar, 0x1D17B, 0x1D182) ||
      in_range(scalar, 0x1D185, 0x1D18B) ||
      in_range(scalar, 0x1D1AA, 0x1D1AD) ||
      in_range(scalar, 0x1D242, 0x1D244) ||
      in_range(scalar, 0x1DA00, 0x1DA36) ||
      in_range(scalar, 0x1DA3B, 0x1DA6C) || scalar == 0x1DA75 ||
      scalar == 0x1DA84 || in_range(scalar, 0x1DA9B, 0x1DA9F) ||
      in_range(scalar, 0x1DAA1, 0x1DAAF) ||
      in_range(scalar, 0x1E000, 0x1E006) ||
      in_range(scalar, 0x1E008, 0x1E018) ||
      in_range(scalar, 0x1E01B, 0x1E021) ||
      in_range(scalar, 0x1E023, 0x1E024) ||
      in_range(scalar, 0x1E026, 0x1E02A) ||
      in_range(scalar, 0x1E130, 0x1E136) || scalar == 0x1E2AE ||
      in_range(scalar, 0x1E2EC, 0x1E2EF) ||
      in_range(scalar, 0x1E8D0, 0x1E8D6) ||
      in_range(scalar, 0x1E944, 0x1E94A) ||
      in_range(scalar, 0x1F3FB, 0x1F3FB) ||
      in_range(scalar, 0xE0100, 0xE01EF)) {
    return 0;
  }
  if (in_range(scalar, 0x1100, 0x115F) || scalar == 0x2329 ||
      scalar == 0x232A || in_range(scalar, 0x2E80, 0xA4CF) ||
      in_range(scalar, 0xAC00, 0xD7A3) || in_range(scalar, 0xF900, 0xFAFF) ||
      in_range(scalar, 0xFE10, 0xFE19) || in_range(scalar, 0xFE30, 0xFE6F) ||
      in_range(scalar, 0xFF00, 0xFF60) || in_range(scalar, 0xFFE0, 0xFFE6) ||
      in_range(scalar, 0x1F300, 0x1F64E) ||
      in_range(scalar, 0x1F900, 0x1F9FF) ||
      in_range(scalar, 0x20000, 0x2FFFD) ||
      in_range(scalar, 0x30000, 0x3FFFD)) {
    return 2;
  }
  return 1;
}

u32 display_column(std::string_view bytes,
                   usize begin,
                   usize end,
                   u32 initial_column,
                   u32 tab_width) {
  u32 column = initial_column;
  for (usize at = begin; at < end && at < bytes.size();) {
    const Utf8Scalar scalar = decode_utf8(bytes, at);
    at += scalar.length;
    if (scalar.valid && scalar.value == '\t') {
      const u32 width = tab_width == 0 ? 1 : tab_width;
      column = ((column - 1) / width + 1) * width + 1;
      continue;
    }
    column += scalar.valid ? scalar_display_width(scalar.value) : 1;
  }
  return column;
}

}  // namespace text
