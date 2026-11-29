; Crux highlighting for Zed (Zed theme capture names). Syntax only.
; Later patterns take priority, so general rules come first and specific ones after.

; ------------------------------------------------------------------ identifiers

(identifier) @variable

(type_identifier) @type

((type_identifier) @type.builtin
  (#match? @type.builtin "^(bool|void|never|char|byte|u8|u16|u32|u64|u128|usize|i8|i16|i32|i64|i128|isize|f32|f64|c_[a-z_]+|Self|Slice|SliceMut|StringView)$"))

((identifier) @type
  (#eq? @type "Self"))

((identifier) @variable.special
  (#eq? @variable.special "self"))

(field_identifier) @property

(parameter
  name: (identifier) @variable.parameter)

(wildcard_pattern) @variable.special
(rest_pattern) @operator

; ------------------------------------------------------------------ declarations

(module_declaration
  (module_path (identifier) @namespace))

(import_declaration
  path: (module_path (identifier) @namespace))

(import_item
  path: (module_path (identifier) @namespace))

(scoped_identifier
  path: (identifier) @namespace)

(scoped_type_identifier
  path: (identifier) @namespace)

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
  name: (type_identifier) @type)

(conformance_item
  interface: (type_identifier) @type)

(conformance_item
  interface: (generic_type type: (type_identifier) @type))

(conformance_item
  interface: (scoped_type_identifier name: (type_identifier) @type))

(conformance_statement
  type: (type_identifier) @type)

(enum_variant
  name: (identifier) @variant)

(variant_expression
  name: (identifier) @variant)

(variant_pattern
  name: (identifier) @variant)

(const_declaration
  name: (identifier) @constant)

; ------------------------------------------------------------------ calls

(call_expression
  function: (identifier) @function)

(call_expression
  function: (scoped_identifier
    name: (identifier) @function))

(call_expression
  function: (member_expression
    member: (field_identifier) @function.method))

(call_expression
  function: (generic_expression
    function: (member_expression
      member: (field_identifier) @function.method)))

((call_expression
  function: (identifier) @function.builtin)
  (#match? @function.builtin "^(ok|err)$"))

(constructor_pattern
  (identifier) @function.builtin
  (#match? @function.builtin "^(ok|err)$"))

(annotation
  "@" @attribute
  name: (annotation_path (identifier) @attribute))

; ------------------------------------------------------------------ keywords

[
  "module" "import" "as"
  "fn" "struct" "union" "enum" "interface" "impl" "distinct" "type"
  "let" "var" "const" "own" "unsafe" "extern" "export" "inline" "noinline" "reflect" "ref" "params"
  "if" "else" "match" "for" "in" "while" "break" "continue" "return"
  "fails" "try" "wraps" "async" "await" "spawn" "tasks"
  "new" "move" "drop" "defer" "discard" "from" "static_assert" "test" "panics"
] @keyword

(label) @label
(visibility_modifier) @keyword
(mutable_specifier) @keyword
(raw_specifier) @keyword
(struct_declaration layout: _ @keyword)
(enum_declaration layout: _ @keyword)
(linkage "C" @keyword)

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

["(" ")" "[" "]" "{" "}"] @punctuation.bracket
["," ";" ":" "::" "."] @punctuation.delimiter

; ------------------------------------------------------------------ literals

(integer_literal) @number
(float_literal) @number
(string_literal) @string
(raw_string_literal) @string
(raw_interpolated_string_literal) @string
(interpolated_string_literal "$\"" @string "\"" @string)
(interpolated_content) @string
(brace_escape) @string.escape
(format_specifier) @string.special
(interpolation "{" @punctuation.special "}" @punctuation.special)

(const_parameter
  name: (identifier) @constant)

(call_expression
  function: (generic_expression
    function: (identifier) @function))

(call_expression
  function: (generic_expression
    function: (scoped_identifier
      name: (identifier) @function)))
(char_literal) @character
(escape_sequence) @string.escape
(boolean_literal) @boolean
(null_literal) @constant

; ------------------------------------------------------------------ comments

(line_comment) @comment
(block_comment) @comment

((line_comment) @comment.doc
  (#match? @comment.doc "^///"))
