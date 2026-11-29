; Crux symbols for outline / tags (tree-sitter tags conventions).

(module_declaration
  path: (module_path) @name) @definition.module

(function_declaration
  receiver: (_)
  name: (identifier) @name) @definition.method

(function_declaration
  !receiver
  name: (identifier) @name) @definition.function

(destructor_declaration
  type: (_) @name) @definition.method

(struct_declaration
  name: (type_identifier) @name) @definition.class

(enum_declaration
  name: (type_identifier) @name) @definition.class

(interface_declaration
  name: (type_identifier) @name) @definition.interface

; IS1: `T impl I, J;` (named by its target) and `type T.Name = X;`.
(conformance_statement
  type: (_) @name) @definition.class

(associated_type_definition
  name: (type_identifier) @name) @definition.type

(distinct_declaration
  name: (type_identifier) @name) @definition.type

(type_alias_declaration
  name: (type_identifier) @name) @definition.type

(const_declaration
  name: (identifier) @name) @definition.constant

(global_declaration
  name: (identifier) @name) @definition.variable

(field_declaration
  name: (field_identifier) @name) @definition.field

(enum_variant
  name: (identifier) @name) @definition.constant

(call_expression
  function: [
    (identifier) @name
    (scoped_identifier name: (identifier) @name)
    (member_expression member: (field_identifier) @name)
  ]) @reference.call

(import_declaration
  path: (module_path) @name) @reference.module

(import_item
  path: (module_path) @name) @reference.module
