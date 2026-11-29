; Crux indentation (nvim-treesitter conventions).

[
  (block)
  (declaration_list)
  (field_declaration_list)
  (enum_variant_list)
  (variant_field_list)
  (initializer_list)
  (match_block)
  (value_block)
  (parameter_list)
  (arguments)
  (array_expression)
  (field_pattern_list)
] @indent.begin

[
  "}"
  ")"
  "]"
] @indent.branch @indent.end

[
  (line_comment)
  (block_comment)
  (string_literal)
  (raw_string_literal)
  (raw_interpolated_string_literal)
  (interpolated_string_literal)
] @indent.ignore
