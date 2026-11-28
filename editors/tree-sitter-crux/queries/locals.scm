; Crux local scopes and definitions (syntax only, best effort).

; Scopes
(source_file) @local.scope
(function_declaration) @local.scope
(destructor_declaration) @local.scope
(closure_expression) @local.scope
(block) @local.scope
(for_statement) @local.scope
(for_in_statement) @local.scope
(match_arm) @local.scope

; Definitions
(parameter
  name: (identifier) @local.definition)

(let_declaration
  name: (identifier) @local.definition)

(let_condition
  pattern: (identifier) @local.definition)

(for_in_statement
  pattern: (identifier) @local.definition)

(tuple_binding_pattern
  name: (identifier) @local.definition)

(field_binding
  name: (field_identifier) @local.definition .)

(field_binding
  (identifier) @local.definition)

(tuple_pattern
  (identifier) @local.definition)

(capture
  name: (identifier) @local.definition)

(constructor_pattern
  (identifier) @local.definition)

(field_pattern
  name: (field_identifier) @local.definition
  !pattern)

(field_pattern
  pattern: (identifier) @local.definition)

(type_parameter
  name: (type_identifier) @local.definition)

(const_parameter
  name: (identifier) @local.definition)

; References
(identifier) @local.reference
