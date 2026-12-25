// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/bag.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "base/hash.h"
#include "diag/diagnostic.h"
#include "diag/origin.h"
#include "diag/span.h"
#include "diag/stage.h"
#include "fpag/base/numeric.h"
#include "fpag/base/result.h"

namespace diag {

namespace {

bool add_size(usize& total, usize amount) {
  if (amount > std::numeric_limits<usize>::max() - total) {
    return false;
  }
  total += amount;
  return true;
}

class PayloadCursor {
 public:
  explicit PayloadCursor(u8* base) : base_(base) {}

  void* allocate(usize bytes, usize align) {
    const usize misaligned = size_ % align;
    const usize padding = misaligned == 0 ? 0 : align - misaligned;
    if (!add_size(size_, padding) || !add_size(size_, bytes)) {
      overflow_ = true;
      return nullptr;
    }
    void* const result = base_ == nullptr ? nullptr : base_ + size_ - bytes;
    return result;
  }

  std::string_view text(std::string_view value) {
    if (value.empty()) {
      return {};
    }
    void* const memory = allocate(value.size(), alignof(char));
    if (base_ == nullptr) {
      return value;
    }
    std::memcpy(memory, value.data(), value.size());
    return {static_cast<char*>(memory), value.size()};
  }

  template <typename T>
  T* array(const T* values, u32 count) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (count == 0) {
      return nullptr;
    }
    void* const memory = allocate(sizeof(T) * count, alignof(T));
    if (base_ == nullptr) {
      return nullptr;
    }
    std::memcpy(memory, values, sizeof(T) * count);
    return static_cast<T*>(memory);
  }

  template <typename T>
  T* object(const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    void* const memory = allocate(sizeof(T), alignof(T));
    if (base_ == nullptr) {
      return nullptr;
    }
    std::memcpy(memory, &value, sizeof(T));
    return static_cast<T*>(memory);
  }

  [[nodiscard]] usize size() const { return size_; }
  [[nodiscard]] bool overflow() const { return overflow_; }
  [[nodiscard]] bool writing() const { return base_ != nullptr; }

 private:
  u8* base_;
  usize size_ = 0;
  bool overflow_ = false;
};

Origin copy_origin(PayloadCursor& cursor, const Origin& source) {
  Origin out = source;
  switch (source.kind) {
    case OriginKind::Text: break;
    case OriginKind::Argument: {
      ArgumentOrigin& value = out.storage.argument;
      value.name = cursor.text(value.name);
      value.token = cursor.text(value.token);
      value.value = cursor.text(value.value);
      break;
    }
    case OriginKind::Path: {
      PathOrigin& value = out.storage.path;
      value.path = cursor.text(value.path);
      value.error.system_message = cursor.text(value.error.system_message);
      break;
    }
    case OriginKind::Configuration: break;
    case OriginKind::Process: {
      ProcessOrigin& value = out.storage.process;
      value.tool = cursor.text(value.tool);
      value.program = cursor.text(value.program);
      value.output_path = cursor.text(value.output_path);
      const std::string_view* const arguments = source.storage.process.argv;
      const u32 count = source.storage.process.argument_count;
      std::string_view* const copied_argv = cursor.array(arguments, count);
      value.argv = copied_argv;
      for (u32 i = 0; i < count; ++i) {
        const std::string_view copied = cursor.text(arguments[i]);
        if (cursor.writing()) {
          copied_argv[i] = copied;
        }
      }
      value.standard_output.prefix = cursor.text(value.standard_output.prefix);
      value.standard_output.suffix = cursor.text(value.standard_output.suffix);
      value.standard_error.prefix = cursor.text(value.standard_error.prefix);
      value.standard_error.suffix = cursor.text(value.standard_error.suffix);
      break;
    }
  }
  return out;
}

Annotation copy_annotation(PayloadCursor& cursor, const Annotation& source) {
  Annotation out = source;
  out.origin = copy_origin(cursor, source.origin);
  out.message = cursor.text(source.message);
  return out;
}

Suggestion copy_suggestion(PayloadCursor& cursor, const Suggestion& source) {
  Suggestion out = source;
  out.message = cursor.text(source.message);
  TextEdit* const edits = cursor.array(source.edits, source.edit_count);
  out.edits = edits;
  for (u32 i = 0; i < source.edit_count; ++i) {
    const std::string_view replacement =
        cursor.text(source.edits[i].replacement);
    if (cursor.writing()) {
      edits[i].replacement = replacement;
    }
  }
  return out;
}

struct PayloadCopy {
  Diagnostic diagnostic;
  usize bytes = 0;
  bool overflow = false;
};

PayloadCopy copy_payload(const Diagnostic& source, u8* base) {
  PayloadCursor cursor(base);
  Diagnostic out = source;
  out.message = cursor.text(source.message);
  out.check_name = cursor.text(source.check_name);
  if (source.has_primary) {
    out.primary = copy_annotation(cursor, source.primary);
  }
  Annotation* const related =
      cursor.array(source.related, source.related_count);
  out.related = related;
  for (u32 i = 0; i < source.related_count; ++i) {
    const Annotation copied = copy_annotation(cursor, source.related[i]);
    if (cursor.writing()) {
      related[i] = copied;
    }
  }
  Note* const notes = cursor.array(source.notes, source.note_count);
  out.notes = notes;
  for (u32 i = 0; i < source.note_count; ++i) {
    const std::string_view message = cursor.text(source.notes[i].message);
    if (cursor.writing()) {
      notes[i].message = message;
    }
  }
  Suggestion* const suggestions =
      cursor.array(source.suggestions, source.suggestion_count);
  out.suggestions = suggestions;
  for (u32 i = 0; i < source.suggestion_count; ++i) {
    const Suggestion copied = copy_suggestion(cursor, source.suggestions[i]);
    if (cursor.writing()) {
      suggestions[i] = copied;
    }
  }
  if (source.details != nullptr) {
    Hint hint = *source.details;
    hint.text = cursor.text(hint.text);
    out.details = cursor.object(hint);
  }
  return PayloadCopy{out, cursor.size(), cursor.overflow()};
}

bool same_annotations(const Annotation* a, const Annotation* b, u32 count) {
  for (u32 i = 0; i < count; ++i) {
    if (!(a[i] == b[i])) {
      return false;
    }
  }
  return true;
}

bool same_diagnostic(const Diagnostic& a, const Diagnostic& b) {
  if (a.severity != b.severity || a.code != b.code ||
      a.check_name != b.check_name || a.message != b.message ||
      a.has_primary != b.has_primary || a.related_count != b.related_count ||
      a.note_count != b.note_count ||
      a.suggestion_count != b.suggestion_count ||
      a.incomplete != b.incomplete) {
    return false;
  }
  if (a.has_primary && !(a.primary == b.primary)) {
    return false;
  }
  if (!same_annotations(a.related, b.related, a.related_count)) {
    return false;
  }
  for (u32 i = 0; i < a.note_count; ++i) {
    if (!(a.notes[i] == b.notes[i])) {
      return false;
    }
  }
  for (u32 i = 0; i < a.suggestion_count; ++i) {
    if (!(a.suggestions[i] == b.suggestions[i])) {
      return false;
    }
  }
  if ((a.details == nullptr) != (b.details == nullptr)) {
    return false;
  }
  return a.details == nullptr || *a.details == *b.details;
}

class DiagnosticHash {
 public:
  void number(u64 value) {
    u8 bytes[8];
    for (u32 i = 0; i < 8; ++i) {
      bytes[i] = static_cast<u8>(value >> (i * 8));
    }
    hash_.update(std::span<const u8>(bytes, sizeof bytes));
  }

  void text(std::string_view value) {
    number(value.size());
    hash_.update(value);
  }

  void origin(const Origin& value) {
    number(static_cast<u64>(value.kind));
    switch (value.kind) {
      case OriginKind::Text: {
        const TextOrigin& text = value.storage.text;
        number(text.file);
        number(text.offset);
        number(text.length);
        number(text.has_range);
        break;
      }
      case OriginKind::Argument: {
        const ArgumentOrigin& argument = value.storage.argument;
        number(argument.argv_index);
        number(argument.value_index);
        number(argument.has_name);
        number(argument.has_value);
        text(argument.name);
        text(argument.token);
        text(argument.value);
        break;
      }
      case OriginKind::Path: {
        const PathOrigin& path = value.storage.path;
        text(path.path);
        number(static_cast<u64>(path.operation));
        number(static_cast<u64>(path.error.kind));
        number(path.error.has_system_code);
        number(static_cast<u64>(path.error.system_code));
        text(path.error.system_message);
        break;
      }
      case OriginKind::Configuration: {
        const ConfigurationOrigin& config = value.storage.configuration;
        number(static_cast<u64>(config.field));
        number(static_cast<u64>(config.reason));
        break;
      }
      case OriginKind::Process: {
        const ProcessOrigin& process = value.storage.process;
        text(process.tool);
        text(process.program);
        number(process.argument_count);
        for (u32 i = 0; i < process.argument_count; ++i) {
          text(process.argv[i]);
        }
        number(static_cast<u64>(process.status));
        number(process.has_status_code);
        number(static_cast<u32>(process.status_code));
        text(process.output_path);
        output(process.standard_output);
        output(process.standard_error);
        break;
      }
    }
  }

  void annotation(const Annotation& value) {
    origin(value.origin);
    text(value.message);
    number(static_cast<u64>(value.role));
  }

  void suggestion(const Suggestion& value) {
    text(value.message);
    number(static_cast<u64>(value.kind));
    number(static_cast<u64>(value.applicability));
    number(value.edit_count);
    for (u32 i = 0; i < value.edit_count; ++i) {
      number(value.edits[i].span.file);
      number(value.edits[i].span.offset);
      number(value.edits[i].span.length);
      text(value.edits[i].replacement);
    }
  }

  [[nodiscard]] u64 digest() const { return hash_.digest(); }

 private:
  void output(const CapturedOutput& value) {
    text(value.prefix);
    text(value.suffix);
    number(value.total_bytes);
    number(value.truncated);
  }

  base::Hash64Stream hash_;
};

u64 hash_diagnostic(const Diagnostic& value) {
  DiagnosticHash hash;
  hash.number(static_cast<u64>(value.severity));
  hash.number(value.code.has_value()
                  ? (static_cast<u64>(value.code->stage) << 8) | value.code->id
                  : 1ull << 32);
  hash.text(value.check_name);
  hash.text(value.message);
  hash.number(value.has_primary);
  if (value.has_primary) {
    hash.annotation(value.primary);
  }
  hash.number(value.related_count);
  for (u32 i = 0; i < value.related_count; ++i) {
    hash.annotation(value.related[i]);
  }
  hash.number(value.note_count);
  for (u32 i = 0; i < value.note_count; ++i) {
    hash.number(static_cast<u64>(value.notes[i].kind));
    hash.text(value.notes[i].message);
  }
  hash.number(value.suggestion_count);
  for (u32 i = 0; i < value.suggestion_count; ++i) {
    hash.suggestion(value.suggestions[i]);
  }
  hash.number(value.details != nullptr);
  if (value.details != nullptr) {
    hash.number(static_cast<u64>(value.details->kind));
    hash.text(value.details->text);
  }
  hash.number(value.incomplete);
  return hash.digest();
}

}  // namespace

u32 DiagBag::grown_capacity() const {
  return capacity_ == 0        ? INITIAL_CAPACITY
         : capacity_ > ~0u / 2 ? ~0u
                               : capacity_ * 2;
}

bool DiagBag::has_room_for(usize bytes, usize align) const {
  const usize at = arena_->size();
  const usize misaligned = at % align;
  const usize padding = misaligned == 0 ? 0 : align - misaligned;
  return arena_->capacity() - at >= padding + bytes;
}

u32 DiagBag::drop(Severity severity) {
  ++dropped_count_;
  if (severity == Severity::Error) {
    ++dropped_errors_;
  }
  return size_;
}

u32 DiagBag::append_rich(const Diagnostic& diagnostic) {
  char clipped[MAX_MESSAGE_BYTES + 3];
  Diagnostic full = diagnostic;
  if (full.message.size() > MAX_MESSAGE_BYTES) {
    std::memcpy(clipped, full.message.data(), MAX_MESSAGE_BYTES);
    std::memcpy(clipped + MAX_MESSAGE_BYTES, "...", 3);
    full.message = {clipped, sizeof clipped};
    full.incomplete = true;
  }

  const auto try_store = [this](const Diagnostic& value,
                                const PayloadCopy& measured) -> bool {
    if (measured.overflow) {
      return false;
    }
    const usize growth =
        size_ == capacity_ ? sizeof(Diagnostic) * grown_capacity() : 0;
    usize occupied = arena_->size();
    const auto reserve = [this, &occupied](usize bytes, usize align) {
      const usize misaligned = occupied % align;
      const usize padding = misaligned == 0 ? 0 : align - misaligned;
      return add_size(occupied, padding) && add_size(occupied, bytes) &&
             occupied <= arena_->capacity();
    };
    if ((growth != 0 && !reserve(growth, alignof(Diagnostic))) ||
        (measured.bytes != 0 &&
         !reserve(measured.bytes, alignof(std::max_align_t)))) {
      return false;
    }
    if (growth != 0) {
      auto* const entries =
          static_cast<Diagnostic*>(arena_->alloc(growth, alignof(Diagnostic)));
      if (entries == nullptr) {
        return false;
      }
      for (u32 i = 0; i < size_; ++i) {
        entries[i] = entries_[i];
      }
      entries_ = entries;
      capacity_ = grown_capacity();
    }
    u8* payload = nullptr;
    if (measured.bytes != 0) {
      payload = static_cast<u8*>(
          arena_->alloc(measured.bytes, alignof(std::max_align_t)));
      if (payload == nullptr) {
        return false;
      }
    }
    const PayloadCopy copied = copy_payload(value, payload);
    if (copied.overflow || copied.bytes != measured.bytes) {
      return false;
    }
    entries_[size_] = copied.diagnostic;
    ++size_;
    if (value.severity == Severity::Error) {
      ++error_count_;
    } else if (value.severity == Severity::Warning) {
      ++warning_count_;
    }
    return true;
  };

  const PayloadCopy measured = copy_payload(full, nullptr);
  if (try_store(full, measured)) {
    return size_ - 1;
  }

  Diagnostic core = full;
  core.related = nullptr;
  core.related_count = 0;
  core.notes = nullptr;
  core.note_count = 0;
  core.suggestions = nullptr;
  core.suggestion_count = 0;
  core.details = nullptr;
  core.incomplete = true;
  const PayloadCopy core_measured = copy_payload(core, nullptr);
  if (try_store(core, core_measured)) {
    return size_ - 1;
  }

  core.has_primary = false;
  core.primary = {};
  const PayloadCopy minimal_measured = copy_payload(core, nullptr);
  if (try_store(core, minimal_measured)) {
    return size_ - 1;
  }
  return drop(full.severity);
}

u32 DiagBag::push(Severity severity,
                  std::optional<Code> code,
                  Span primary,
                  bool has_primary,
                  std::string_view message) {
  Diagnostic diagnostic;
  diagnostic.severity = severity;
  diagnostic.code = code;
  diagnostic.message = message;
  if (has_primary) {
    diagnostic.has_primary = true;
    diagnostic.primary = Annotation{text_origin(primary), {}};
  }
  return append_rich(diagnostic);
}

std::string_view DiagBag::intern(std::string_view bytes) const {
  if (bytes.empty()) {
    return {};
  }
  char* const mem =
      static_cast<char*>(arena_->alloc(bytes.size(), alignof(char)));
  if (mem == nullptr) {
    return {};
  }
  std::memcpy(mem, bytes.data(), bytes.size());
  return {mem, bytes.size()};
}

base::Result<void, BagError> DiagBag::label(
    u32 index,
    std::initializer_list<Label> labels) {
  return relate(index, [&](DiagnosticBuilder& builder) {
    for (const Label& item : labels) {
      builder.related(item.span, item.message);
    }
  });
}

base::Result<void, BagError> DiagBag::relate(
    u32 index,
    const std::function<void(DiagnosticBuilder&)>& attach) {
  if (index >= size_) {
    return base::make_err(BagError::InvalidIndex);
  }
  DiagnosticBuilder builder = build_message(Severity::Error, {});
  attach(builder);
  Diagnostic& diagnostic = entries_[index];
  const u32 old_count = diagnostic.related_count;
  const u32 total = old_count + static_cast<u32>(builder.related_.size());
  usize needed = sizeof(Annotation) * total;
  for (const Annotation& annotation : builder.related_) {
    if (!add_size(needed, annotation.message.size())) {
      diagnostic.incomplete = true;
      return base::make_ok();
    }
  }
  if (!has_room_for(needed, alignof(Annotation))) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  Annotation* const annotations = static_cast<Annotation*>(
      arena_->alloc(sizeof(Annotation) * total, alignof(Annotation)));
  if (annotations == nullptr) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  for (u32 i = 0; i < old_count; ++i) {
    annotations[i] = diagnostic.related[i];
  }
  u32 at = old_count;
  for (const Annotation& annotation : builder.related_) {
    Annotation copy = annotation;
    copy.message = intern(copy.message);
    annotations[at++] = copy;
  }
  diagnostic.related = annotations;
  diagnostic.related_count = at;
  return base::make_ok();
}

base::Result<void, BagError> DiagBag::label_composed(u32 index,
                                                     Span span,
                                                     std::string_view message) {
  return label(index, {Label{span, message}});
}

base::Result<void, BagError> DiagBag::label_primary(u32 index,
                                                    std::string_view message) {
  if (index >= size_) {
    return base::make_err(BagError::InvalidIndex);
  }
  if (!has_room_for(message.size(), alignof(char))) {
    entries_[index].incomplete = true;
    return base::make_ok();
  }
  entries_[index].primary.message = intern(message);
  return base::make_ok();
}

base::Result<void, BagError> DiagBag::attach_hint(u32 index, Hint hint) {
  if (index >= size_) {
    return base::make_err(BagError::InvalidIndex);
  }
  const usize needed = sizeof(Hint) + hint.text.size();
  if (!has_room_for(needed, alignof(Hint))) {
    entries_[index].incomplete = true;
    return base::make_ok();
  }
  Hint* const mem =
      static_cast<Hint*>(arena_->alloc(sizeof(Hint), alignof(Hint)));
  if (mem == nullptr) {
    entries_[index].incomplete = true;
    return base::make_ok();
  }
  *mem = Hint{hint.kind, intern(hint.text)};
  entries_[index].details = mem;
  return base::make_ok();
}

base::Result<void, BagError> DiagBag::attach_fix(u32 index,
                                                 Fix replacement,
                                                 Applicability applicability) {
  if (index >= size_) {
    return base::make_err(BagError::InvalidIndex);
  }
  Diagnostic& diagnostic = entries_[index];
  const u32 old_count = diagnostic.suggestion_count;
  const u32 total = old_count + 1;
  const usize needed = sizeof(Suggestion) * total + sizeof(TextEdit) +
                       replacement.replacement.size();
  if (!has_room_for(needed, alignof(Suggestion))) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  auto* const suggestions = static_cast<Suggestion*>(
      arena_->alloc(sizeof(Suggestion) * total, alignof(Suggestion)));
  auto* const edit = static_cast<TextEdit*>(
      arena_->alloc(sizeof(TextEdit), alignof(TextEdit)));
  if (suggestions == nullptr || edit == nullptr) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  for (u32 i = 0; i < old_count; ++i) {
    suggestions[i] = diagnostic.suggestions[i];
  }
  *edit = TextEdit{replacement.span, intern(replacement.replacement)};
  suggestions[old_count] = Suggestion{
      .message = diagnostic.message,
      .edits = edit,
      .edit_count = 1,
      .kind = replacement.kind,
      .applicability = applicability,
  };
  diagnostic.suggestions = suggestions;
  diagnostic.suggestion_count = total;
  return base::make_ok();
}

base::Result<void, BagError> DiagBag::attach_suggestion(
    u32 index,
    const Suggestion& suggestion,
    std::span<const TextEdit> edits) {
  if (index >= size_) {
    return base::make_err(BagError::InvalidIndex);
  }
  Diagnostic& diagnostic = entries_[index];
  const u32 old_count = diagnostic.suggestion_count;
  const u32 total = old_count + 1;
  usize replacement_bytes = 0;
  for (const TextEdit& edit : edits) {
    replacement_bytes += edit.replacement.size();
  }
  const usize needed = sizeof(Suggestion) * total +
                       sizeof(TextEdit) * edits.size() + replacement_bytes;
  if (!has_room_for(needed, alignof(Suggestion))) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  auto* const suggestions = static_cast<Suggestion*>(
      arena_->alloc(sizeof(Suggestion) * total, alignof(Suggestion)));
  auto* const edit_array = static_cast<TextEdit*>(
      arena_->alloc(sizeof(TextEdit) * edits.size(), alignof(TextEdit)));
  if (suggestions == nullptr || edit_array == nullptr) {
    diagnostic.incomplete = true;
    return base::make_ok();
  }
  for (u32 i = 0; i < old_count; ++i) {
    suggestions[i] = diagnostic.suggestions[i];
  }
  for (usize i = 0; i < edits.size(); ++i) {
    edit_array[i] = TextEdit{edits[i].span, intern(edits[i].replacement)};
  }
  suggestions[old_count] =
      Suggestion{.message = intern(suggestion.message),
                 .edits = edit_array,
                 .edit_count = static_cast<u32>(edits.size()),
                 .kind = suggestion.kind,
                 .applicability = suggestion.applicability};
  diagnostic.suggestions = suggestions;
  diagnostic.suggestion_count = total;
  return base::make_ok();
}

void DiagBag::truncate(u32 size) {
  if (size >= size_) {
    return;
  }
  size_ = size;
  error_count_ = 0;
  warning_count_ = 0;
  for (u32 i = 0; i < size_; ++i) {
    if (entries_[i].severity == Severity::Error) {
      ++error_count_;
    } else if (entries_[i].severity == Severity::Warning) {
      ++warning_count_;
    }
  }
}

void DiagBag::dedup() {
  if (size_ < 2) {
    return;
  }
  usize table_size = 8;
  while (table_size < static_cast<usize>(size_) * 2) {
    table_size *= 2;
  }
  constexpr u32 EMPTY = ~0u;
  std::vector<u32> table(table_size, EMPTY);
  u32 kept = 0;
  u32 errors = 0;
  u32 warnings = 0;
  for (u32 i = 0; i < size_; ++i) {
    const u64 hash = hash_diagnostic(entries_[i]);
    usize slot = static_cast<usize>(hash) & (table_size - 1);
    bool duplicate = false;
    while (table[slot] != EMPTY) {
      if (same_diagnostic(entries_[table[slot]], entries_[i])) {
        duplicate = true;
        break;
      }
      slot = (slot + 1) & (table_size - 1);
    }
    if (duplicate) {
      continue;
    }
    table[slot] = kept;
    if (i != kept) {
      entries_[kept] = entries_[i];
    }
    if (entries_[kept].severity == Severity::Error) {
      ++errors;
    } else if (entries_[kept].severity == Severity::Warning) {
      ++warnings;
    }
    ++kept;
  }
  size_ = kept;
  error_count_ = errors;
  warning_count_ = warnings;
}

void DiagBag::merge(const DiagBag& other) {
  for (u32 i = 0; i < other.size_; ++i) {
    (void)append_rich(other.entries_[i]);
  }
  dropped_count_ += other.dropped_count_;
  dropped_errors_ += other.dropped_errors_;
}

}  // namespace diag
