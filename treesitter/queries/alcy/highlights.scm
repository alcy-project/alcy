; Highlighting for Alcy.
;
; The captures name the kind of thing rather than its spelling, so a theme
; decides what a keyword and a builtin look like. A node with a field says
; what it is (`name`, `field`, `value`); an anonymous token names itself.

; A declaration's name is the thing the declaration introduces. The grammar
; reads a name through `_name` - an identifier, a primitive spelling, or an
; item marker - so the patterns list the three the same way; `self` is a
; receiver and a path segment, never one of these names. An identifier that
; matches nothing above is a plain variable, which is the last capture here
; so that it loses to the ones that mean more.
(function_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @function)
(intrinsic_fn_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @function)
(extern_fn_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @function)
(spec_method
  name: [(identifier) (primitive_type_word) (item_marker_word)] @function.method)
(method_call_expression
  name: [(identifier) (primitive_type_word) (item_marker_word)] @function.method)

(struct_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @type)
(enum_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @type)
(spec_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @type)
(path_type
  (path [(identifier) (primitive_type_word) (item_marker_word)] @type))
(type_parameter
  name: [(identifier) (primitive_type_word) (item_marker_word)] @type.parameter)

(enum_variant
  name: [(identifier) (primitive_type_word) (item_marker_word)] @constructor)
(field_declaration
  name: [(identifier) (primitive_type_word) (item_marker_word)] @property)
(field_pattern
  name: [(identifier) (primitive_type_word) (item_marker_word)] @property)
(field_initializer
  name: [(identifier) (primitive_type_word) (item_marker_word)] @property)

(static_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @constant)
(const_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @constant)
(use_item
  alias: [(identifier) (primitive_type_word) (item_marker_word)] @namespace)

; Keywords -------------------------------------------------------------------

[
  "fn"
  "extern"
  "struct"
  "enum"
  "impl"
  "static"
  "const"
  "use"
] @keyword

; `pub` is a named node of its own, so it is captured by name rather than
; as the anonymous token under it.
(visibility) @keyword

[
  "if"
  "else"
  "loop"
  "while"
  "for"
  "in"
  "ret"
  "match"
] @keyword.control

; The item markers are keywords only in the positions that mark, so each is
; captured under the rule that marks with it. A capture by spelling alone
; would reach the same token inside the word node a name reads through, and
; a variable called `comp` would paint as a keyword.
(comp_block "comp" @keyword.control)
(if_expression "comp" @keyword.control)
(for_expression "comp" @keyword.control)
(function_item "comp" @keyword.control)
(parameter "comp" @keyword.control)
(variadic_parameter "comp" @keyword.control)
(intrinsic_fn_item "intrinsic" @keyword)
(spec_item "intrinsic" @keyword)
(spec_item "spec" @keyword)
(asm_expression "asm" @keyword)

; `break` and `continue` are whole nodes rather than anonymous tokens,
; because each names an expression.
(break_expression) @keyword.control
(continue_expression) @keyword.control

; `self`, `Self`, and `package` are named nodes, since each is a
; path segment rather than an anonymous token.
"as" @keyword.import

(self) @variable.builtin
(self_type) @type.builtin
(package) @keyword.import

[
  "mut"
  "const"
  "unsafe"
] @keyword.modifier

; Types ----------------------------------------------------------------------

(primitive_type) @type.builtin
(str_type) @type.builtin
(char_type) @type.builtin
(rune_type) @type.builtin
(never_type) @type.builtin
(unit_type) @type.builtin

; Literals ------------------------------------------------------------------

(string) @string
(char) @character
(integer) @number
(float) @number
(boolean) @constant.builtin

[
  (line_comment)
  (block_comment)
] @comment
(doc_comment) @comment.documentation

; A `_` in a pattern is a discard, not a name: leave it uncaptured so
; themes render it as plain text instead of a builtin variable.

; Operators and punctuation --------------------------------------------------

[
  "+"
  "-"
  "*"
  "/"
  "%"
  "**"
  "&"
  "|"
  "^"
  "~"
  "<<"
  ">>"
  "&&"
  "||"
  "!"
  "=="
  "!="
  ">"
  "<"
  ">="
  "<="
  "="
  "+="
  "-="
  "*="
  "/="
  "%="
  "**="
  "&="
  "|="
  "^="
  "<<="
  ">>="
  ":="
  "->"
  "=>"
  ".."
  "..="
  "..<"
  "?"
] @operator

(binary_expression operator: _ @operator)
(comparison_expression operator: _ @operator)
(unary_expression operator: _ @operator)
(range_expression operator: _ @operator)
(assignment_statement operator: _ @operator)

; `..` in a parameter stands for the arguments a call collects, so it
; reads as punctuation rather than as an operator.
(variadic_parameter ".." @punctuation.delimiter)

[
  "("
  ")"
  "["
  "]"
  "{"
  "}"
] @punctuation.bracket

[
  ","
  "."
  ":"
  "::"
  ";"
] @punctuation.delimiter

; The fallback, last on purpose: an earlier capture for the same node wins,
; and this one says the least.
(identifier) @variable
; A word spelling a name falls back here the same way, for the positions
; no field pattern reaches: a path segment, a call's callee, a use path.
(primitive_type_word) @variable
(item_marker_word) @variable
