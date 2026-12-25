// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#pragma once

#include <string_view>
#include <type_traits>

#include "diag/span.h"
#include "fpag/base/numeric.h"
#include "source/source.h"

namespace diag {

enum class OriginKind : u8 {
  Text,
  Argument,
  Path,
  Configuration,
  Process,
};

struct TextOrigin {
  source::FileId file = source::UNKNOWN_FILE;
  u32 offset = 0;
  u32 length = 0;
  bool has_range = false;

  friend bool operator==(const TextOrigin&, const TextOrigin&) = default;
};

inline constexpr u32 NO_ARGUMENT_INDEX = ~0u;

struct ArgumentOrigin {
  u32 argv_index = 0;
  u32 value_index = NO_ARGUMENT_INDEX;
  std::string_view name;
  std::string_view token;
  std::string_view value;
  bool has_name = false;
  bool has_value = false;

  friend bool operator==(const ArgumentOrigin&,
                         const ArgumentOrigin&) = default;
};

enum class PathOperation : u8 {
  None,
  Read,
  Write,
  CreateDirectory,
  Execute,
  Map,
  Stat,
};

enum class IoErrorKind : u8 {
  None,
  NotFound,
  OpenFailed,
  MapFailed,
  NotRegular,
  ReadFailed,
  WriteFailed,
  CreateDirectoryFailed,
  SpawnFailed,
  WaitFailed,
  PermissionDenied,
  Other,
};

struct IoError {
  IoErrorKind kind = IoErrorKind::None;
  i64 system_code = 0;
  std::string_view system_message;
  bool has_system_code = false;

  friend bool operator==(const IoError&, const IoError&) = default;
};

struct PathOrigin {
  std::string_view path;
  PathOperation operation = PathOperation::None;
  IoError error;

  friend bool operator==(const PathOrigin&, const PathOrigin&) = default;
};

enum class ConfigurationField : u8 {
  Target,
  Backend,
  OutputKind,
  Profile,
  Linker,
  Output,
};

enum class SelectionReason : u8 {
  Default,
  Fallback,
  Inferred,
};

struct ConfigurationOrigin {
  ConfigurationField field = ConfigurationField::Target;
  SelectionReason reason = SelectionReason::Default;

  friend bool operator==(const ConfigurationOrigin&,
                         const ConfigurationOrigin&) = default;
};

enum class ProcessStatus : u8 {
  Exit,
  Signal,
  SpawnFailed,
  WaitFailed,
};

struct CapturedOutput {
  std::string_view prefix;
  std::string_view suffix;
  u64 total_bytes = 0;
  bool truncated = false;

  friend bool operator==(const CapturedOutput&,
                         const CapturedOutput&) = default;
};

struct ProcessOrigin {
  std::string_view tool;
  std::string_view program;
  const std::string_view* argv = nullptr;
  u32 argument_count = 0;
  ProcessStatus status = ProcessStatus::SpawnFailed;
  i32 status_code = 0;
  bool has_status_code = false;
  std::string_view output_path;
  CapturedOutput standard_output;
  CapturedOutput standard_error;

  friend bool operator==(const ProcessOrigin& a, const ProcessOrigin& b);
};

union OriginStorage {
  TextOrigin text;
  ArgumentOrigin argument;
  PathOrigin path;
  ConfigurationOrigin configuration;
  ProcessOrigin process;

  constexpr OriginStorage() : text{} {}
};

// A trivially-copyable tagged value. DiagBag relocates its entries within an
// arena without running constructors, so a non-trivial variant cannot be used.
struct Origin {
  OriginKind kind = OriginKind::Text;
  OriginStorage storage;

  friend bool operator==(const Origin& a, const Origin& b);
};

static_assert(std::is_trivially_copyable_v<OriginStorage>);
static_assert(std::is_trivially_copyable_v<Origin>);

Origin text_origin(Span span);
Origin file_origin(source::FileId file);
Origin argument_origin(u32 argv_index, std::string_view token);
Origin path_origin(std::string_view path,
                   PathOperation operation,
                   IoError error = {});
Origin configuration_origin(ConfigurationField field, SelectionReason reason);
Origin process_origin(ProcessOrigin process);

enum class AnnotationRole : u8 {
  Context,
  Evaluation,
  // An equal member of a grouped finding: a finding that reports one
  // problem at several places marks every place with this role, and the
  // renderer draws each the way it draws the primary span.
  Peer,
};

struct Annotation {
  Origin origin;
  std::string_view message;
  AnnotationRole role = AnnotationRole::Context;

  friend bool operator==(const Annotation&, const Annotation&) = default;
};

}  // namespace diag
