// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

#include "diag/origin.h"

#include <memory>
#include <new>
#include <string_view>

#include "diag/span.h"
#include "source/source.h"

namespace diag {

bool operator==(const ProcessOrigin& a, const ProcessOrigin& b) {
  if (a.tool != b.tool || a.program != b.program ||
      a.argument_count != b.argument_count || a.status != b.status ||
      a.status_code != b.status_code ||
      a.has_status_code != b.has_status_code ||
      a.output_path != b.output_path ||
      a.standard_output != b.standard_output ||
      a.standard_error != b.standard_error) {
    return false;
  }
  for (u32 i = 0; i < a.argument_count; ++i) {
    if (a.argv[i] != b.argv[i]) {
      return false;
    }
  }
  return true;
}

bool operator==(const Origin& a, const Origin& b) {
  if (a.kind != b.kind) {
    return false;
  }
  switch (a.kind) {
    case OriginKind::Text: return a.storage.text == b.storage.text;
    case OriginKind::Argument: return a.storage.argument == b.storage.argument;
    case OriginKind::Path: return a.storage.path == b.storage.path;
    case OriginKind::Configuration:
      return a.storage.configuration == b.storage.configuration;
    case OriginKind::Process: return a.storage.process == b.storage.process;
  }
  return false;
}

Origin text_origin(Span span) {
  Origin out;
  out.kind = OriginKind::Text;
  std::construct_at(&out.storage.text,
                    TextOrigin{span.file, span.offset, span.length, true});
  return out;
}

Origin file_origin(source::FileId file) {
  Origin out;
  out.kind = OriginKind::Text;
  std::construct_at(&out.storage.text, TextOrigin{file, 0, 0, false});
  return out;
}

Origin argument_origin(u32 argv_index, std::string_view token) {
  Origin out;
  out.kind = OriginKind::Argument;
  std::construct_at(&out.storage.argument,
                    ArgumentOrigin{.argv_index = argv_index,
                                   .value_index = NO_ARGUMENT_INDEX,
                                   .name = {},
                                   .token = token,
                                   .value = {},
                                   .has_name = false,
                                   .has_value = false});
  return out;
}

Origin path_origin(std::string_view path,
                   PathOperation operation,
                   IoError error) {
  Origin out;
  out.kind = OriginKind::Path;
  std::construct_at(&out.storage.path, PathOrigin{path, operation, error});
  return out;
}

Origin configuration_origin(ConfigurationField field, SelectionReason reason) {
  Origin out;
  out.kind = OriginKind::Configuration;
  std::construct_at(&out.storage.configuration,
                    ConfigurationOrigin{field, reason});
  return out;
}

Origin process_origin(ProcessOrigin process) {
  Origin out;
  out.kind = OriginKind::Process;
  std::construct_at(&out.storage.process, process);
  return out;
}

}  // namespace diag
