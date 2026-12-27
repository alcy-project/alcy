; Code navigation for Alcy: what is defined here and what is referred to.
;
; A name is read through `_name`, so every capture below lists the three
; nodes a name can be: an identifier, a primitive spelling, or an item
; marker. `self` is a receiver and a path segment, never one of them.

; Definitions ---------------------------------------------------------------

(function_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.function

(intrinsic_fn_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.function

(extern_fn_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.function

(spec_method
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.method

(struct_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.class

(enum_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.class

(enum_variant
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.constant

(spec_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.interface

(type_parameter
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.type.parameter

(field_declaration
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.field

(static_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.constant

(const_item
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.constant

(parameter
  pattern: (identifier_pattern
    name: [(identifier) (primitive_type_word) (item_marker_word)] @name)) @definition.parameter

(parameter
  pattern: (mut_identifier_pattern
    name: [(identifier) (primitive_type_word) (item_marker_word)] @name)) @definition.parameter

(variadic_parameter
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.parameter

(declaration_statement
  pattern: (identifier_pattern
    name: [(identifier) (primitive_type_word) (item_marker_word)] @name)) @definition.variable

(declaration_statement
  pattern: (mut_identifier_pattern
    name: [(identifier) (primitive_type_word) (item_marker_word)] @name)) @definition.variable

; References -----------------------------------------------------------------

; A path that is the whole callee of a call names the function being called.
(call_expression
  function: (path_expression
    path: (path
      [(identifier) (primitive_type_word) (item_marker_word)] @name))) @reference.call

(method_call_expression
  name: [(identifier) (primitive_type_word) (item_marker_word)] @name) @reference.call

; A qualified path names the item it ends in.
(path_expression
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name .)) @reference.call

(path_expression
  path: (path
    . [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.call

; A field or a variant reached through a path.
(struct_expression
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.class

(tuple_variant_pattern
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.class

(struct_pattern
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.class

(unit_variant_pattern
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.class

; An import names what it brings in.
(use_item
  path: (path
    [(identifier) (primitive_type_word) (item_marker_word)] @name)) @reference.module

(use_item
  alias: [(identifier) (primitive_type_word) (item_marker_word)] @name) @definition.module
