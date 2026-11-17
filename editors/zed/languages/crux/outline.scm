(module_declaration
  "module" @context
  path: (module_path) @name) @item

(function_declaration
  "fn" @context
  receiver: (type_identifier)? @context
  name: (identifier) @name) @item

(destructor_declaration
  "drop" @context
  "fn" @context
  type: (_) @name) @item

(struct_declaration
  ["struct" "union"] @context
  name: (type_identifier) @name) @item

(field_declaration
  name: (field_identifier) @name) @item

(enum_declaration
  "enum" @context
  name: (type_identifier) @name) @item

(enum_variant
  name: (identifier) @name) @item

(interface_declaration
  "interface" @context
  name: (type_identifier) @name) @item

(impl_declaration
  "impl" @context
  interface: (_) @name) @item

(distinct_declaration
  "distinct" @context
  name: (type_identifier) @name) @item

(type_alias_declaration
  "type" @context
  name: (type_identifier) @name) @item

(const_declaration
  "const" @context
  name: (identifier) @name) @item

(global_declaration
  ["let" "var"] @context
  name: (identifier) @name) @item
