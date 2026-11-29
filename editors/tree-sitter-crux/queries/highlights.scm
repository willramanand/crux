; Crux syntax highlighting (tree-sitter standard capture names).
; Syntax only: no name resolution. Later patterns win in the tree-sitter CLI,
; so general identifier rules come first and specific ones after.

; ------------------------------------------------------------------ identifiers

(identifier) @variable

(type_identifier) @type

((type_identifier) @type.builtin
  (#match? @type.builtin "^(bool|void|never|char|byte|u8|u16|u32|u64|u128|usize|i8|i16|i32|i64|i128|isize|f32|f64|c_[a-z_]+|Self|Slice|SliceMut|StringView)$"))

((identifier) @type.builtin
  (#eq? @type.builtin "Self"))

((identifier) @variable.builtin
  (#eq? @variable.builtin "self"))

(field_identifier) @property

(parameter
  name: (identifier) @variable.parameter)

(type_parameter
  name: (type_identifier) @type.parameter)

(const_parameter
  name: (identifier) @constant)

(call_expression
  function: (generic_expression
    function: (identifier) @function.call))

(call_expression
  function: (generic_expression
    function: (scoped_identifier
      name: (identifier) @function.call)))

; ------------------------------------------------------------------ declarations

(module_declaration
  (module_path (identifier) @module))

(import_declaration
  path: (module_path (identifier) @module))

(import_declaration
  alias: (identifier) @type)

(import_item
  path: (module_path (identifier) @module))

(import_item
  alias: (identifier) @type)

(scoped_identifier
  path: (identifier) @module)

(scoped_type_identifier
  path: (identifier) @module)

(function_declaration
  name: (identifier) @function)

(function_declaration
  receiver: (type_identifier) @type)

; IS1: `fn q::Sq.m`, `fn Vec3.Mul<f32>.mul`, `type T.Name = X;`, `struct S impl I, J`, `T impl I;`.
(function_declaration
  receiver: (scoped_type_identifier name: (type_identifier) @type))

(function_declaration
  interface: (type_identifier) @type)

(function_declaration
  interface: (generic_type type: (type_identifier) @type))

(associated_type_definition
  receiver: (type_identifier) @type)

(associated_type_definition
  interface: (type_identifier) @type)

(associated_type_definition
  interface: (generic_type type: (type_identifier) @type))

(associated_type_definition
  name: (type_identifier) @type.definition)

(conformance_item
  interface: (type_identifier) @type)

(conformance_item
  interface: (generic_type type: (type_identifier) @type))

(conformance_item
  interface: (scoped_type_identifier name: (type_identifier) @type))

(conformance_statement
  type: (type_identifier) @type)

(struct_declaration
  name: (type_identifier) @type.definition)

(enum_declaration
  name: (type_identifier) @type.definition)

(enum_variant
  name: (identifier) @constant)

(variant_field
  name: (field_identifier) @property)

(field_declaration
  name: (field_identifier) @property)

(const_declaration
  name: (identifier) @constant)

(interface_declaration
  name: (type_identifier) @type.definition)

(distinct_declaration
  name: (type_identifier) @type.definition)

(type_alias_declaration
  name: (type_identifier) @type.definition)

(associated_type_declaration
  name: (type_identifier) @type.definition)

(associated_type_path
  name: (type_identifier) @type)

; ------------------------------------------------------------------ calls

(call_expression
  function: (identifier) @function.call)

(call_expression
  function: (scoped_identifier
    name: (identifier) @function.call))

(call_expression
  function: (member_expression
    member: (field_identifier) @function.method.call))

(call_expression
  function: (generic_expression
    function: (member_expression
      member: (field_identifier) @function.method.call)))

((call_expression
  function: (identifier) @function.builtin)
  (#match? @function.builtin "^(ok|err)$"))

(constructor_pattern
  (identifier) @function.builtin
  (#match? @function.builtin "^(ok|err)$"))

(variant_expression
  name: (identifier) @constant)

(variant_pattern
  name: (identifier) @constant)

(annotation
  "@" @attribute
  name: (annotation_path (identifier) @attribute))

; ------------------------------------------------------------------ literals

(integer_literal) @number
(float_literal) @number.float
(string_literal) @string
(raw_string_literal) @string
(raw_interpolated_string_literal) @string
(interpolated_string_literal "$\"" @string "\"" @string)
(interpolated_content) @string
(brace_escape) @string.escape
(format_specifier) @string.special
(interpolation "{" @punctuation.special "}" @punctuation.special)
(char_literal) @character
(escape_sequence) @string.escape
(boolean_literal) @boolean
(null_literal) @constant.builtin

; ------------------------------------------------------------------ comments

(line_comment) @comment
(block_comment) @comment

((line_comment) @comment.documentation
  (#match? @comment.documentation "^///"))

; ------------------------------------------------------------------ keywords

[
  "module"
  "import"
  "as"
] @keyword.import

[
  "fn"
] @keyword.function

[
  "struct"
  "union"
  "enum"
  "interface"
  "impl"
  "distinct"
  "type"
] @keyword.type

[
  "let"
  "var"
  "const"
  "own"
  "unsafe"
  "extern"
  "export"
  "inline"
  "noinline"
  "reflect"
  "ref"
  "params"
] @keyword.modifier

[
  "if"
  "else"
  "match"
] @keyword.conditional

[
  "for"
  "in"
  "while"
  "break"
  "continue"
] @keyword.repeat

; L5 loop labels: `outer: while`, `break outer;`.
(label) @label

[
  "return"
] @keyword.return

[
  "fails"
  "try"
  "wraps"
] @keyword.exception

[
  "async"
  "await"
  "gen"
  "yield"
  "spawn"
  "tasks"
] @keyword.coroutine

[
  "new"
  "move"
  "drop"
  "defer"
  "discard"
  "from"
  "for"
  "static_assert"
  "test"
  "panics"
] @keyword

(visibility_modifier) @keyword.modifier
(mutable_specifier) @keyword.modifier
(raw_specifier) @keyword.modifier
(wildcard_pattern) @variable.builtin
(rest_pattern) @operator

(struct_declaration layout: _ @keyword.modifier)
(enum_declaration layout: _ @keyword.modifier)
(linkage "C" @keyword.modifier)

; ------------------------------------------------------------------ operators

[
  "=" "+=" "-=" "*=" "/=" "%=" "&=" "|=" "^=" "<<=" ">>=" "+%=" "-%=" "*%="
  "+" "-" "*" "/" "%" "+%" "-%" "*%"
  "==" "!=" "<" "<=" ">" ">="
  "&&" "||" "!"
  "&" "|" "^" "~" "<<" ">>"
  "??"
  "=>"
  "..=" ".."
] @operator

; ------------------------------------------------------------------ punctuation

["(" ")" "[" "]" "{" "}"] @punctuation.bracket
["," ";" ":" "::" "."] @punctuation.delimiter
