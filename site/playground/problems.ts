// Copyright 2026 The Alcy Project Authors
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// The diagnostics list. Diagnostics arrive as the compiler's JSON array;
// this module renders them, keeps the last set for a language switch, and
// maps a click back to the source range.

import { elements } from "./elements.js";
import { syncScroll } from "./editor.js";
import { t } from "../shared/site.js";
import { state } from "./state.js";
import { byteToUtf16Map, utf16IndexAtByte } from "./textutil.js";
import type { Diagnostic, DiagnosticCode, Severity, TextRange } from "./types.js";

function lineColumnAt(text: string, index: number): { line: number; column: number } {
  let line = 1;
  let lineStart = 0;
  for (let i = 0; i < index; i++) {
    if (text.charCodeAt(i) === 10) {
      line++;
      lineStart = i + 1;
    }
  }
  return { line, column: index - lineStart + 1 };
}

function primaryRange(diagnostic: Diagnostic): TextRange | null {
  if (diagnostic.primary?.origin.kind !== "text") {
    return null;
  }
  return diagnostic.primary.origin.range;
}

function selectionRangeFor(range: TextRange): { start: number; end: number } {
  const text = elements.source.value;
  const table = byteToUtf16Map(text);
  const start = utf16IndexAtByte(table, range.byte_offset);
  const end = utf16IndexAtByte(table, range.byte_offset + range.byte_length);
  return { start, end };
}

function selectSpan(range: TextRange): void {
  const { start, end } = selectionRangeFor(range);
  const text = elements.source.value;
  const { line } = lineColumnAt(text, start);
  const lineHeight = Number.parseFloat(getComputedStyle(elements.source).lineHeight) || 20;
  const firstVisible = elements.source.scrollTop / lineHeight;
  const visibleLines = elements.source.clientHeight / lineHeight;
  elements.source.focus();
  elements.source.setSelectionRange(start, end);
  if (line < firstVisible + 2 || line > firstVisible + visibleLines - 2) {
    elements.source.scrollTop = Math.max(0, (line - 3) * lineHeight);
  }
  syncScroll();
}

function codeLabel(code: DiagnosticCode | null): string {
  // The compiler's JSON may omit the field outright.
  if (code == null) {
    return "";
  }
  return `${code.component} ${code.id}`;
}

// The badge says how loud the loudest diagnostic is rather than always
// reading as an error.
function worstSeverity(diagnostics: Diagnostic[]): Severity {
  let worst: Severity = "note";
  for (const diagnostic of diagnostics) {
    const severity = diagnostic.severity ?? "error";
    if (severity === "error") {
      return "error";
    }
    if (severity === "warning") {
      worst = "warning";
    }
  }
  return worst;
}

export function renderDiagnostics(diagnostics: Diagnostic[]): void {
  state.lastDiagnostics = diagnostics;
  state.compilerErrorShown = false;
  elements.problems.replaceChildren();
  elements.problemsEmpty.hidden = diagnostics.length > 0;
  elements.problemsCount.hidden = diagnostics.length === 0;
  elements.problemsCount.textContent = String(diagnostics.length);
  elements.problemsCount.dataset.severity = worstSeverity(diagnostics);

  const text = elements.source.value;
  const table = diagnostics.some((diagnostic) => primaryRange(diagnostic) !== null)
    ? byteToUtf16Map(text)
    : null;

  for (const diagnostic of diagnostics) {
    const range = primaryRange(diagnostic);
    const item = document.createElement("li");
    const severityName: Severity = diagnostic.severity ?? "error";
    item.className =
      severityName === "warning" || severityName === "note" ? severityName : "error";

    const head = document.createElement("div");
    head.className = "problem-head";

    const severity = document.createElement("span");
    severity.className = `severity ${severityName}`;
    severity.textContent = t(`severity.${severityName}`);
    head.append(severity);

    if (range !== null && table !== null) {
      const start = utf16IndexAtByte(table, range.byte_offset);
      const computed = lineColumnAt(text, start);
      const line = range.start?.line ?? computed.line;
      const column = range.start?.column ?? computed.column;
      const file = diagnostic.primary?.origin.kind === "text"
        ? diagnostic.primary.origin.file
        : null;
      const location = document.createElement("span");
      location.className = "problem-location";
      location.textContent = `${file ?? "source"}:${line}:${column}`;
      head.append(location);
    }

    const label = codeLabel(diagnostic.code);
    if (label !== "") {
      const code = document.createElement("span");
      code.className = "problem-code";
      code.textContent = label;
      head.append(code);
    }

    const message = document.createElement("div");
    message.className = "problem-message";
    message.textContent = diagnostic.message ?? "";

    item.append(head, message);
    for (const annotation of diagnostic.related) {
      if (annotation.message === null) {
        continue;
      }
      const related = document.createElement("div");
      related.className = "problem-related";
      related.textContent = annotation.message;
      item.append(related);
    }
    for (const note of diagnostic.notes) {
      const element = document.createElement("div");
      element.className = "problem-note";
      element.textContent = `${note.kind}: ${note.message}`;
      item.append(element);
    }
    for (const suggestion of diagnostic.suggestions) {
      const element = document.createElement("div");
      element.className = "problem-suggestion";
      element.textContent = `help: ${suggestion.message}`;
      item.append(element);
    }
    if (diagnostic.incomplete) {
      const incomplete = document.createElement("div");
      incomplete.className = "problem-note";
      incomplete.textContent = "additional context could not be stored";
      item.append(incomplete);
    }
    if (range !== null) {
      item.addEventListener("click", () => selectSpan(range));
    }
    elements.problems.append(item);
  }
}

// Re-renders what is on screen, for a language switch.
export function renderLast(): void {
  renderDiagnostics(state.lastDiagnostics);
}
