/**
 * Tree-sitter grammar for Crux (syntax only).
 *
 * The grammar recognizes syntax; it does not decide meaning. It follows the shared
 * compiler parser (src/parser.cpp) and the representative grammar in
 * docs/Crux_Language_Spec.md section 20, and also accepts approved forward syntax
 * that the compiler still rejects as unsupported (generic arguments, pointer and array
 * types, array literals, indexing, interfaces, conformances, closures, `extern C`/`export C`,
 * `unsafe`, `tasks`/`await`/`spawn`). Accepting a form here never means the compiler
 * accepts it.
 *
 * @file Crux grammar for tree-sitter
 * @license UNLICENSED
 */

/* eslint-disable arrow-parens */
/* eslint-disable camelcase */
/* eslint-disable-next-line spaced-comment */
/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

// Operator precedence mirrors Parser::precedence in src/parser.cpp. `as` binds tighter
// than every binary operator; prefix operators (`-`, `!`, `&`, `*`, `move`, `try`, ...)
// take an operand at cast level; calls, member access and indexing bind tightest.
const PREC = {
  assign: -1,
  closure: 0,
  range: 0,
  nullish: 1,
  or: 2,
  and: 3,
  bit_or: 4,
  bit_xor: 5,
  bit_and: 6,
  equality: 7,
  comparison: 8,
  shift: 9,
  additive: 10,
  multiplicative: 11,
  // Spec 20: `cast_expr = unary_expression "as" type`, so prefix operators bind tighter than
  // `as` (`*p as u64` = `(*p) as u64`, CX-463), which binds tighter than `*` / `/`.
  cast: 12,
  unary: 13,
  postfix: 14,
};

/**
 * @param {RuleOrLiteral} rule
 * @param {RuleOrLiteral} separator
 */
function sep1(rule, separator) {
  return seq(rule, repeat(seq(separator, rule)));
}

/** Comma separated list with an optional trailing comma (spec section 3). */
function commaSep(rule) {
  return optional(commaSep1(rule));
}

function commaSep1(rule) {
  return seq(sep1(rule, ','), optional(','));
}

module.exports = grammar({
  name: 'crux',

  word: $ => $.identifier,

  // `float_literal` (`1.5`, `1.`, `1._0`, `1e5`, suffixes) comes from src/scanner.c, which
  // mirrors lex() in src/parser.cpp: a `.` not followed by `.` makes a float, so `0..10` stays
  // an integer + range. A regex token cannot look ahead past the `.`.
  externals: $ => [$.float_literal],

  extras: $ => [/\s/, $.line_comment, $.block_comment],

  supertypes: $ => [$._declaration, $._statement, $._expression, $._type, $._pattern],

  conflicts: $ => [
    // `import a::b` (path ends) vs `import a::{..}` (the group follows `::`): the token after decides.
    [$.module_path],
    // `m::offset_of<T>(` = a field-path call or a plain generic call (`(1)`); the operand decides.
    [$.scoped_identifier, $._offset_of_scoped],
    // `{}` at statement start or after `=>` is a block; elsewhere an initializer.
    [$.block, $.initializer_list],
    // D1107: `if (c) {` = a statement condition or a parenthesized `if` expression condition;
    // `{ .. }` after it = a statement block or an `if` expression arm.
    [$.condition, $.parenthesized_expression],
    [$.block, $.value_block],
    // `{ outer: while` (L5 loop label) vs `{ x: 1 }` (initializer field); the next token decides.
    [$._loop_label, $._field_identifier],
    // `match x {` / `if let v = x {`: the scrutinee never takes a named initializer.
    [$._scrutinee, $.struct_expression],
    // `export C const NAME: T = v;` vs `export C const fn f()`.
    [$.function_modifiers, $.const_declaration],
    // `a < b` comparison vs `f<T>(..)` type arguments (D560) vs `for (S<T> { .. } in ..)`: GLR keeps both.
    [$._scrutinee, $.generic_expression],
    [$._scrutinee, $.generic_expression, $._type_identifier],
    [$.struct_expression, $._type_identifier],
    [$._binding_element, $._scrutinee],
    [$.field_binding_list, $.initializer_list],
    [$.scoped_identifier, $._type_identifier],
    // `x as T.name` is a cast then a member access; `Self.Unit` in a type slot is an associated type.
    [$._atom_type, $.associated_type_path],
    // `&raw;` / `&raw.f` / `&raw - 1` borrow a name `raw`; `&raw x` / `&raw *p` / `&raw(x)` take a raw
    // address (D595): GLR keeps both, dynamic precedence picks (raw_address_expression).
    [$._scrutinee, $.raw_address_expression],
    // `raw {` = a name `raw` then a block / match arms, or an initializer of a type `raw`
    // (`&raw { a: 1 }`): GLR keeps both, the scrutinee drops the initializer.
    [$._scrutinee, $.struct_expression],
    [$._scrutinee, $.struct_expression, $.raw_address_expression],
    // IS1: `fn T.m` vs `fn T.I.m` / `fn T.I<A>.m` vs method generics `fn T.m<C>(`: the token after
    // the next `.` / `>` decides (GLR keeps both, as the compiler's qualifier_follows scan does).
    [$._receiver_path],
  ],

  rules: {
    source_file: $ => repeat($._item),

    _item: $ => choice(
      $.module_declaration,
      $.import_declaration,
      $._declaration,
    ),

    // ---------------------------------------------------------------- comments

    // `///` documentation comments are line comments; queries tell them apart.
    line_comment: _ => token(seq('//', /[^\r\n]*/)),

    // Non-nesting block comments.
    block_comment: _ => token(seq('/*', /[^*]*\*+([^/*][^*]*\*+)*/, '/')),

    // ---------------------------------------------------------------- modules

    module_declaration: $ => seq(
      'module',
      field('path', $.module_path),
      ';',
    ),

    import_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier), // R5.3d `pub import a::X;` re-export
      'import',
      $._import_tree,
      ';',
    ),

    // D1104 grouped imports: `import a::{X, b::{Y, Z as W}};` (each leaf one flat import).
    _import_tree: $ => choice(
      seq(field('path', $.module_path), optional(seq('as', field('alias', $.identifier)))),
      seq(field('path', $.module_path), '::', field('group', $.import_group)),
    ),

    import_group: $ => seq('{', commaSep1($.import_item), '}'),

    import_item: $ => $._import_tree,

    module_path: $ => sep1($.identifier, '::'),

    // `@target::os("windows")` and later namespaced annotations (`@json::member("x")`).
    annotations: $ => repeat1($.annotation),

    annotation: $ => seq(
      '@',
      field('name', $.annotation_path),
      optional(choice(
        field('arguments', $.arguments),
        field('initializer', $.initializer_list),
      )),
    ),

    annotation_path: $ => sep1($.identifier, '::'),

    // ---------------------------------------------------------------- declarations

    _declaration: $ => choice(
      $.function_declaration,
      $.destructor_declaration,
      $.struct_declaration,
      $.enum_declaration,
      $.const_declaration,
      $.global_declaration,
      $.interface_declaration,
      $.conformance_statement,
      $.associated_type_definition,
      $.distinct_declaration,
      $.type_alias_declaration,
      $.static_assertion,
      $.test_declaration,
    ),

    // L3 (D637, D640): `test "adds" { }` / `test "x" panics P0001 { }`, a module item compiled
    // only by `crux test`. `test` is a keyword only here (a string literal follows).
    test_declaration: $ => seq(
      optional($.annotations),
      'test',
      field('name', $.string_literal),
      optional(seq('panics', field('panic', $.identifier))),
      field('body', $.block),
    ),

    // `static_assert(memory::size_of<H>() == 8, "msg");` (H2.3a, spec section 5): a module item
    // (annotations allowed: `@target::os(..)`) or a block statement; `static_assert` is a keyword.
    static_assertion: $ => seq(
      optional($.annotations),
      'static_assert',
      '(',
      field('condition', $._expression),
      ',',
      // Exactly two operands, the message a plain Text literal (the checker's rule; no raw
      // string, no trailing comma: c-static-assert-ed review nit).
      field('message', $.string_literal),
      ')',
      ';',
    ),

    // SO.2 D939 `pub(std)`, D1106 `pub(pkg)`.
    visibility_modifier: _ => seq('pub', optional(seq('(', choice('pkg', 'std'), ')'))),

    // Formatter order: pub, export C/extern C, unsafe, async / gen, inline/noinline, const.
    // The grammar accepts any order; the compiler validates combinations.
    function_modifiers: $ => repeat1(choice(
      $.linkage,
      'unsafe',
      'async',
      'gen',
      'inline',
      'noinline',
      'const',
    )),

    linkage: _ => seq(choice('export', 'extern'), 'C'),

    function_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      optional($.function_modifiers),
      'fn',
      // IS1 (spec section 11): `fn T.m`, `fn q::Sq.m`, `fn Vec3.Mul<f32>.mul` (qualified member).
      optional(seq($._receiver_path, '.')),
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameter_list),
      optional(seq(':', field('return_type', $._type))),
      optional(field('fails', $.fails_clause)),
      optional(field('borrow_source', $.from_clause)),
      choice(field('body', $.block), field('body', $.expression_body), ';'),
    ),

    // R4b b2 (spec section 4): `=> expression;` means exactly `{ return expression; }`.
    expression_body: $ => seq('=>', field('value', $._expression), ';'),

    fails_clause: $ => seq('fails', field('error', $._type)),

    // Returned-borrow dependency contract: `fn f(a: &T, b: &T): &T from b`.
    // R4b b7: `from self.text` field path; R4-14 (D949): `from a, b` = several sources.
    from_clause: $ => seq(
      'from',
      field('source', $.identifier),
      repeat(seq('.', field('field', $.identifier))),
      repeat(seq(',', field('source', $.identifier))),
    ),

    parameter_list: $ => seq('(', commaSep($.parameter), ')'),

    // R5.8a (D615): contextual `params` before the name; a lone `params` is a name.
    parameter: $ => seq(
      optional(field('variadic', 'params')),
      optional('var'),
      field('name', choice($.identifier, alias('params', $.identifier))),
      ':',
      field('type', $._type),
    ),

    type_parameters: $ => seq('<', commaSep1(choice($.type_parameter, $.const_parameter)), '>'),

    // R4c c1 (D559): `T`, `T: Hash + Eq`, `const N: usize`.
    type_parameter: $ => seq(
      field('name', $._type_identifier),
      optional(seq(':', field('bounds', $.type_bounds))),
    ),

    type_bounds: $ => sep1($._type, '+'),

    const_parameter: $ => seq(
      'const',
      field('name', $.identifier),
      ':',
      field('type', $._type),
    ),

    // `drop fn File(self: &mut File) { ... }`
    destructor_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      'drop',
      'fn',
      field('type', $._type_identifier),
      field('parameters', $.parameter_list),
      // Not legal (E0210), but recognized so highlighting survives while editing.
      optional(seq(':', field('return_type', $._type))),
      optional(field('fails', $.fails_clause)),
      field('body', $.block),
    ),

    struct_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      // `ref struct` (spec section 6 Borrowed structs) may hold borrowed fields.
      optional(field('layout', choice('c', 'reflect', 'ref'))),
      // `c union` is a C-interop layout form (docs/Crux_Language_Spec.md section 14).
      choice('struct', 'union'),
      field('name', $._type_identifier),
      optional(field('type_parameters', $.type_parameters)),
      optional(field('interfaces', $.conformance_list)),
      field('body', $.field_declaration_list),
    ),

    // IS1 (spec section 11): `struct Sprite impl Drawable, Debug`, `impl unsafe Share`, `impl Mul<f32>`.
    conformance_list: $ => seq('impl', sep1($.conformance_item, ',')),

    conformance_item: $ => seq(
      optional(field('unsafe', 'unsafe')),
      field('interface', $._interface_ref),
    ),

    _interface_ref: $ => choice($._type_identifier, $.scoped_type_identifier, $.generic_type),

    // The receiver of `fn T.m` / `type T.Name`: a type path, optionally qualified by one of its
    // conformances (`Vec3.Mul<f32>`, D701).
    _receiver_path: $ => seq(
      field('receiver', choice($._type_identifier, $.scoped_type_identifier)),
      optional(seq('.', field('interface', $._interface_ref))),
    ),

    // IS1 (D700): `u32 impl Hash;`, `q::Sq impl Shape;`, `Holder<T> impl Score;` outside T's module.
    // D710: the target starts at a non-reserved word (a type path, no prefix types).
    conformance_statement: $ => seq(
      optional($.annotations),
      field('type', choice($._type_identifier, $.scoped_type_identifier, $.generic_type)),
      field('interfaces', $.conformance_list),
      ';',
    ),

    // IS1: `type Bytes.Item = u8;`, `type Vec3.Mul<f32>.Output = Vec3;` (module scope).
    associated_type_definition: $ => seq(
      optional($.annotations),
      'type',
      $._receiver_path,
      '.',
      field('name', $._type_identifier),
      '=',
      field('type', $._type),
      ';',
    ),

    field_declaration_list: $ => seq('{', repeat($.field_declaration), '}'),

    field_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      field('name', $._field_identifier),
      ':',
      field('type', $._type),
      optional(seq('=', field('default', $._expression))),
      ';',
    ),

    enum_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      optional(field('layout', 'c')),
      'enum',
      field('name', $._type_identifier),
      optional(field('type_parameters', $.type_parameters)),
      // `c enum Status: u32 { ok = 0, failed = 1 }`
      optional(seq(':', field('representation', $._type))),
      // `enum Shape impl Drawable { .. }`, `c enum Color: u32 impl Hash { .. }` (D709).
      optional(field('interfaces', $.conformance_list)),
      field('body', $.enum_variant_list),
    ),

    enum_variant_list: $ => seq('{', commaSep($.enum_variant), '}'),

    enum_variant: $ => seq(
      optional($.annotations),
      field('name', $.identifier),
      optional(choice(
        field('fields', $.variant_field_list),
        // R4b b3 (spec 8): `io wraps IoError` = one field `cause: IoError`.
        seq('wraps', field('wraps', $._type)),
      )),
      optional(seq('=', field('value', $._expression))),
    ),

    variant_field_list: $ => seq('{', commaSep($.variant_field), '}'),

    variant_field: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      field('name', $._field_identifier),
      ':',
      field('type', $._type),
    ),

    const_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      optional($.linkage),
      'const',
      field('name', $.identifier),
      ':',
      field('type', $._type),
      '=',
      field('value', $._expression),
      ';',
    ),

    // Top-level `let`/`var` (globals are restricted semantically, not syntactically),
    // including C storage: `extern C var state: c_int;`, `export C let v: u32 = 1;`.
    global_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      optional($.linkage),
      $._binding,
      ';',
    ),

    interface_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
      optional(field('unsafe', 'unsafe')),
      'interface',
      field('name', $._type_identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('body', $.declaration_list),
    ),

    declaration_list: $ => seq(
      '{',
      repeat(choice($.function_declaration, $.associated_type_declaration)),
      '}',
    ),

    // R4c c2: `type Unit;` in an interface (a requirement). IS1 C4: the legacy impl block and
    // its `type Unit = i32;` are gone (a parse error); a definition is `type T.Unit = i32;`.
    // DF.3b (D124): `ref type Item;` lets a conformance's Item borrow.
    associated_type_declaration: $ => seq(
      optional('ref'),
      'type',
      field('name', $._type_identifier),
      ';',
    ),

    distinct_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      'distinct',
      field('name', $._type_identifier),
      ':',
      field('type', $._type),
      ';',
    ),

    type_alias_declaration: $ => seq(
      optional($.annotations),
      optional($.visibility_modifier),
      'type',
      field('name', $._type_identifier),
      optional(field('type_parameters', $.type_parameters)),
      '=',
      field('type', $._type),
      ';',
    ),

    // ---------------------------------------------------------------- types

    // `&Enemy?` is `(&Enemy)?` and `own Image?` is `(own Image)?` (spec section 5).
    _type: $ => choice($.optional_type, $._prefix_type),

    optional_type: $ => prec(1, seq(field('type', $._prefix_type), '?')),

    _prefix_type: $ => choice($.owned_type, $.reference_type, $._postfix_type),

    owned_type: $ => seq('own', field('type', $._prefix_type)),

    reference_type: $ => seq(
      '&',
      optional($.mutable_specifier),
      field('type', $._prefix_type),
    ),

    mutable_specifier: _ => 'mut',

    _postfix_type: $ => choice($.pointer_type, $.array_type, $._atom_type),

    // H2.1a raw pointers: `u8*`, `const u8*` (pointee read-only), `u8**`, `u8*?` (nullable).
    pointer_type: $ => prec(-1, seq(field('type', choice($._postfix_type, $.const_pointee)), '*')),

    // `const` qualifies only the pointee of a raw pointer; `const T` alone is not a type.
    // `const T[N]*` (spec raw_pointee): the pointee may be a fixed array.
    const_pointee: $ => prec(2, seq('const', field('type', choice($._atom_type, $.array_type)))),

    array_type: $ => prec(1, seq(
      field('element', $._postfix_type),
      '[',
      field('length', $._expression),
      ']',
    )),

    _atom_type: $ => choice(
      $._type_identifier,
      $.scoped_type_identifier,
      $.generic_type,
      $.associated_type_path,
      $.parenthesized_type,
      $.tuple_type,
      $.function_type,
    ),

    // `Self.Unit`: an associated type of the conforming type (interfaces, `fn T.m` bodies).
    associated_type_path: $ => prec.dynamic(-1, seq(
      field('base', $._type_identifier),
      '.',
      field('name', $._type_identifier),
    )),

    scoped_type_identifier: $ => seq(
      field('path', choice($.identifier, $.scoped_identifier)),
      '::',
      field('name', $._type_identifier),
    ),

    generic_type: $ => prec(-1, seq(
      field('type', choice($._type_identifier, $.scoped_type_identifier)),
      field('arguments', $.type_arguments),
    )),

    // D559: a type, or an integer / char literal (optionally `-`) for a `const` parameter.
    type_arguments: $ => seq('<', commaSep1(choice($._type, $.const_argument)), '>'),

    const_argument: $ => choice(
      seq(optional('-'), $.integer_literal),
      $.char_literal,
    ),

    parenthesized_type: $ => seq('(', $._type, ')'),

    tuple_type: $ => seq('(', $._type, ',', commaSep1($._type), ')'),

    // Function pointer `fn(Type, Type): Result` (R4d d2); C function pointer
    // `extern C fn(..): R` (R6a.7). The result takes the suffixes (D743: `fn(): i32[2]`).
    function_type: $ => prec.right(seq(
      optional($.linkage),
      'fn',
      field('parameters', $.function_type_parameters),
      optional(seq(':', field('return_type', $._type))),
    )),

    // Parameter names are optional documentation: `extern C fn(value: u32): u32`.
    function_type_parameters: $ => seq('(', commaSep(choice($.parameter, $._type)), ')'),

    // ---------------------------------------------------------------- statements

    block: $ => seq('{', repeat($._statement), '}'),

    _statement: $ => choice(
      $.let_declaration,
      $.expression_statement,
      $.if_statement,
      $.while_statement,
      $.for_statement,
      $.for_in_statement,
      $.const_for_statement,
      $.return_statement,
      $.yield_statement,
      $.break_statement,
      $.continue_statement,
      $.defer_statement,
      $.discard_statement,
      $.unsafe_block,
      $.tasks_block,
      $.block,
      $.empty_statement,
      $.static_assertion,
    ),

    _binding: $ => seq(
      choice('let', 'var'),
      field('name', $.identifier),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('value', $._expression))),
    ),

    let_declaration: $ => seq(
      choice(
        $._binding,
        seq(
          choice('let', 'var'),
          field('pattern', choice($.tuple_binding_pattern, $.struct_binding_pattern)),
          optional(seq(':', field('type', $._type))),
          '=',
          field('value', $._expression),
        ),
      ),
      ';',
    ),

    tuple_binding_pattern: $ => seq(
      '(',
      $._binding_element,
      ',',
      choice(
        seq($.rest_pattern, optional(',')),
        seq($._binding_element, repeat(seq(',', $._binding_element)), optional(seq(',', optional(seq($.rest_pattern, optional(',')))))),
      ),
      ')',
    ),

    _binding_element: $ => choice(
      $.wildcard_pattern,
      seq(optional('var'), field('name', $.identifier)),
      $.tuple_binding_pattern,
      $.struct_binding_pattern,
    ),

    struct_binding_pattern: $ => seq(
      optional(field('type', choice($._type_identifier, $.scoped_type_identifier, $.generic_type))),
      $.field_binding_list,
    ),

    field_binding_list: $ => seq(
      '{',
      optional(choice(
        seq($.rest_pattern, optional(',')),
        seq(sep1($.field_binding, ','), optional(seq(',', optional(seq($.rest_pattern, optional(',')))))),
      )),
      '}',
    ),

    field_binding: $ => choice(
      seq(optional('var'), field('name', $._field_identifier)),
      seq(field('name', $._field_identifier), ':', field('binding', $._binding_element)),
    ),

    rest_pattern: _ => '..',

    expression_statement: $ => choice(
      seq($._expression, ';'),
      // A statement `match` needs no trailing semicolon.
      prec(1, $.match_expression),
    ),

    empty_statement: _ => ';',

    if_statement: $ => seq(
      'if',
      field('condition', choice($.condition, $.let_condition)),
      field('consequence', $.block),
      optional(field('alternative', $.else_clause)),
    ),

    condition: $ => seq('(', $._expression, ')'),

    // `if let name = optional { ... }`; the scrutinee cannot be a named initializer.
    let_condition: $ => seq(
      'let',
      field('pattern', $._pattern),
      '=',
      field('value', $._scrutinee),
    ),

    else_clause: $ => seq('else', choice($.block, $.if_statement)),

    // L5: `outer: while (...)` / `outer: for (...)`, `break outer;` / `continue outer;`.
    while_statement: $ => seq(
      optional($._loop_label),
      'while',
      field('condition', choice($.condition, $.let_condition)),
      field('body', $.block),
    ),

    // C-style `for (init; condition; increment)`. Init and increment may be bindings.
    for_statement: $ => seq(
      optional($._loop_label),
      'for',
      '(',
      optional(field('initializer', choice(alias($._binding, $.let_declaration), $._expression))),
      ';',
      optional(field('condition', $._expression)),
      ';',
      optional(field('update', choice(alias($._binding, $.let_declaration), $._expression))),
      ')',
      field('body', $.block),
    ),

    // L1 / L2: `for (x in a..b)` / `for ((i, x) in xs.enumerate())` / `for ({ x, y } in pts)`.
    for_in_statement: $ => seq(
      optional($._loop_label),
      'for',
      '(',
      field('pattern', choice($.identifier, $.tuple_binding_pattern, $.struct_binding_pattern)),
      'in',
      field('value', $._expression),
      ')',
      field('body', $.block),
    ),

    // UA.2 / UA.4 / UA.5: `const for [<F: Bound>] (f in meta::fields<T>()) { ... }`.
    const_for_statement: $ => seq(
      'const',
      'for',
      optional(field('type_parameters', $.type_parameters)),
      '(',
      field('name', $.identifier),
      'in',
      field('value', $._expression),
      ')',
      field('body', $.block),
    ),

    return_statement: $ => seq('return', optional($._expression), ';'),
    // R9 step 8 (D652): `yield e;` in a `gen fn` body (the compiler refuses it elsewhere).
    yield_statement: $ => seq('yield', $._expression, ';'),

    _loop_label: $ => seq(field('label', alias($.identifier, $.label)), ':'),

    break_statement: $ => seq('break', optional(field('label', alias($.identifier, $.label))), ';'),

    continue_statement: $ => seq('continue', optional(field('label', alias($.identifier, $.label))), ';'),

    defer_statement: $ => seq('defer', $._expression, ';'),

    discard_statement: $ => seq('discard', $._expression, ';'),

    unsafe_block: $ => seq('unsafe', $.block),

    tasks_block: $ => seq('tasks', $.block),

    // ---------------------------------------------------------------- expressions

    _expression: $ => choice(
      $._scrutinee,
      $.struct_expression,
      $.variant_initializer,
    ),

    // Every expression form except a trailing named initializer (`Name { ... }`), which
    // `match` and `if let` scrutinees do not accept (src/parser.cpp: named_initializer).
    _scrutinee: $ => choice(
      $.identifier,
      // `raw` is contextual (D595): a name everywhere but right before an `&raw` operand.
      // Same static precedence as raw_address_expression so GLR keeps both readings.
      prec(PREC.unary, alias($.raw_specifier, $.identifier)),
      $.scoped_identifier,
      alias($._generic_scoped_identifier, $.scoped_identifier),
      $.integer_literal,
      $.float_literal,
      $.char_literal,
      $.string_literal,
      $.raw_string_literal,
      $.interpolated_string_literal,
      $.raw_interpolated_string_literal,
      $.boolean_literal,
      $.null_literal,
      $.parenthesized_expression,
      $.tuple_expression,
      $.array_expression,
      $.array_repeat_expression,
      $.initializer_list,
      $.variant_expression,
      $.new_expression,
      $.call_expression,
      $.member_expression,
      $.index_expression,
      $.unary_expression,
      $.reference_expression,
      $.raw_address_expression,
      $.dereference_expression,
      $.move_expression,
      $.try_expression,
      $.await_expression,
      $.spawn_expression,
      $.cast_expression,
      $.binary_expression,
      $.range_expression,
      $.assignment_expression,
      $.match_expression,
      $.if_expression,
      $.closure_expression,
    ),

    scoped_identifier: $ => seq(
      field('path', choice($.identifier, $.scoped_identifier)),
      '::',
      // `a::offset_of` stays a plain path where no field-path call follows.
      field('name', choice($.identifier, alias('offset_of', $.identifier))),
    ),

    // `Vec<u8>::new()`, `m::Pair<u8, i32>::make(1)`: a generic path then `::` (D560: `::` after
    // the matching `>` keeps the type arguments). Shown as a scoped_identifier.
    _generic_scoped_identifier: $ => seq(
      field('path', $.generic_expression),
      '::',
      field('name', $.identifier),
    ),

    // `size_of<i32>()`, `mem::swap<T>(a, b)`, `Pair<u8, i32> { .. }` (D560: the compiler reads
    // `<` as type arguments iff the matching `>` is followed by `(`, `.`, `::` or `{`; GLR keeps
    // both readings here and the dynamic precedence prefers this one).
    generic_expression: $ => prec.dynamic(1, seq(
      // R4c c3: generic methods with explicit args, `S.m<T>(..)` / `v.m<T>(..)`.
      field('function', choice($.identifier, $.scoped_identifier, $.member_expression)),
      field('type_arguments', $.type_arguments),
    )),

    parenthesized_expression: $ => seq('(', $._expression, ')'),

    tuple_expression: $ => seq('(', $._expression, ',', commaSep1($._expression), ')'),

    // prec.dynamic(-2): see raw_address_expression.
    array_expression: $ => prec.dynamic(-2, seq('[', commaSep($._expression), ']')),

    // `[value; count]` (R1c): `count` is a constant expression the compiler folds.
    // prec.dynamic(-2): see raw_address_expression.
    array_repeat_expression: $ => prec.dynamic(-2, seq(
      '[',
      field('value', $._expression),
      ';',
      field('count', $._expression),
      ']',
    )),

    // Unnamed `{ field: value }` initializer (needs an expected type).
    // prec.dynamic(-2): see raw_address_expression.
    initializer_list: $ => prec.dynamic(-2, seq('{', commaSep($.field_initializer), '}')),

    field_initializer: $ => seq(
      field('name', $._field_identifier),
      ':',
      field('value', $._expression),
    ),

    // `Player { ... }`, `graphics::Texture { ... }`, `Event.count { ... }`.
    // In `match`/`if let` scrutinees the compiler never reads `{` as an initializer;
    // GLR keeps both readings and the negative dynamic precedence drops this one there.
    struct_expression: $ => choice(
      prec.dynamic(-1, seq(
        field('type', choice($.identifier, $.scoped_identifier, $.member_expression,
          $.generic_expression)),
        field('body', $.initializer_list),
      )),
      // `&raw { a: 1 }` = a borrow of the initializer of a type `raw` (compiler
      // raw_address_follows: `{` is no raw operand): +1 beats the raw reading's -1. Static
      // precedence = the name reading's (PREC.unary) so `match raw {` / `if let a = raw {`
      // keep the scrutinee name (no `{` initializer there) instead of a shift to an ERROR.
      prec.dynamic(1, prec(PREC.unary, seq(
        field('type', alias($.raw_specifier, $.identifier)),
        field('body', $.initializer_list),
      ))),
    ),

    // `.quit`, `.invalid` in `err(.invalid)`.
    // prec.dynamic(-2): see raw_address_expression.
    variant_expression: $ => prec.dynamic(-2, seq('.', field('name', $.identifier))),

    // `.resize { width: 1, height: 2 }`
    variant_initializer: $ => prec(PREC.postfix, seq(
      field('variant', $.variant_expression),
      field('body', $.initializer_list),
    )),

    new_expression: $ => seq(
      'new',
      field('type', choice($._type_identifier, $.scoped_type_identifier, $.generic_type)),
      field('body', $.initializer_list),
    ),

    call_expression: $ => prec(PREC.postfix, choice(
      seq(
        field('function', choice($._expression, $.generic_expression)),
        field('arguments', $.arguments),
      ),
      // `memory::offset_of<T>(.a.b)` (H2.3a slice 2, D669): the operand is a field path, not a
      // leading-dot variant; `offset_of` is a contextual keyword after `::` only.
      seq(
        field('function', alias($._offset_of_function, $.generic_expression)),
        field('arguments', alias($._field_path_arguments, $.arguments)),
      ),
    )),

    _offset_of_function: $ => seq(
      field('function', alias($._offset_of_scoped, $.scoped_identifier)),
      field('type_arguments', $.type_arguments),
    ),

    _offset_of_scoped: $ => seq(
      field('path', choice($.identifier, $.scoped_identifier)),
      '::',
      field('name', alias('offset_of', $.identifier)),
    ),

    _field_path_arguments: $ => seq('(', $.field_path, ')'),

    field_path: $ => repeat1(seq('.', $._field_identifier)),

    arguments: $ => seq('(', commaSep($._expression), ')'),

    member_expression: $ => prec(PREC.postfix, seq(
      field('object', choice($._expression, $.generic_expression)),
      '.',
      field('member', choice($._field_identifier, $.integer_literal, $.float_literal)),
    )),

    index_expression: $ => prec(PREC.postfix, seq(
      field('object', $._expression),
      '[',
      field('index', choice($._expression, alias($._open_range, $.range_expression))),
      ']',
    )),

    // L1 (D628): `a..b` / `a..=b` (a `std::ops::Range` value or a `for` head).
    range_expression: $ => prec.left(PREC.range, seq(
      field('start', $._expression),
      field('operator', choice('..', '..=')),
      field('end', $._expression),
    )),

    // Slicing only (D632): `xs[..b]`, `xs[..=b]`, `xs[a..]`, `xs[..]`.
    _open_range: $ => choice(
      seq(field('operator', choice('..', '..=')), field('end', $._expression)),
      seq(field('start', $._expression), field('operator', '..')),
      field('operator', '..'),
    ),

    // prec.dynamic(-2): see raw_address_expression.
    unary_expression: $ => prec.dynamic(-2, prec(PREC.unary, seq(
      field('operator', choice('-', '-%', '+', '!', '~')),
      field('operand', $._expression),
    ))),

    reference_expression: $ => prec(PREC.unary, seq(
      '&',
      optional($.mutable_specifier),
      // `&raw;` / `&raw.f` / `&raw - 1` / `&raw as T` borrow a name `raw` (D595).
      field('value', $._expression),
    )),

    // `&raw x` / `&raw mut x` / `&raw *p` / `&raw (*p).f` (H2.1b, D595, D661: `raw` is contextual
    // right after `&`).
    // Mirrors src/parser.cpp raw_address_follows: the raw form iff the next token is `mut`, a
    // non-keyword word, an operand keyword (`true` `false` `null` `move` `new` `match` `try`
    // `await`), a number / char / text literal, `*` or `(` (D661: `&raw (*p).f`, `&raw(x)`);
    // anything else borrows a name `raw`. GLR keeps both readings: this rule's +1 picks the raw
    // form; the -2 on the operand forms that start with another token (`variant_expression` `.`,
    // `unary_expression` `-` `!` `~` `+`, `array_expression` / `array_repeat_expression` `[`,
    // `initializer_list` `{`) hands those back to the borrow (`&raw - 1` = `&raw` minus 1,
    // `&raw [0]` = index, `&raw { .. }` = initializer of `raw`). `spawn` / `fn` / `!` have no
    // borrow reading (error either way). `&raw &x` stays raw (both readings hold one `&` node).
    raw_address_expression: $ => prec.dynamic(1, prec(PREC.unary, seq(
      '&',
      $.raw_specifier,
      optional($.mutable_specifier),
      field('value', $._expression),
    ))),

    raw_specifier: _ => 'raw',

    dereference_expression: $ => prec(PREC.unary, seq('*', field('value', $._expression))),

    move_expression: $ => prec(PREC.unary, seq('move', field('value', $._expression))),

    try_expression: $ => prec(PREC.unary, seq('try', field('value', $._expression))),

    await_expression: $ => prec(PREC.unary, seq('await', field('value', $._expression))),

    spawn_expression: $ => prec(PREC.unary, seq('spawn', field('value', $._expression))),

    cast_expression: $ => prec.left(PREC.cast, seq(
      field('value', $._expression),
      'as',
      field('type', $._type),
    )),

    binary_expression: $ => {
      const table = [
        [PREC.or, '||'],
        [PREC.and, '&&'],
        [PREC.bit_or, '|'],
        [PREC.bit_xor, '^'],
        [PREC.bit_and, '&'],
        [PREC.equality, choice('==', '!=')],
        [PREC.comparison, choice('<', '<=', '>', '>=')],
        [PREC.shift, choice('<<', '>>')],
        [PREC.additive, choice('+', '-', '+%', '-%')],
        [PREC.multiplicative, choice('*', '/', '%', '*%')],
      ];
      return choice(
        // `??` is right associative and short-circuits.
        prec.right(PREC.nullish, seq(
          field('left', $._expression),
          field('operator', '??'),
          field('right', $._expression),
        )),
        // `&raw &x` = `(&raw) & x` (compiler raw_address_follows: `&` is no raw operand): the
        // +2 on `&` outweighs the raw reading's +1; no other GLR conflict reaches it.
        ...table.map(([precedence, operator]) => prec.dynamic(operator === '&' ? 2 : 0,
          prec.left(precedence, seq(
            field('left', $._expression),
            // @ts-ignore
            field('operator', operator),
            field('right', $._expression),
          )))),
      );
    },

    // Assignment is a statement in the compiler; it is an expression here so `for`
    // updates and recovery stay simple.
    assignment_expression: $ => prec.right(PREC.assign, seq(
      field('left', $._expression),
      field('operator', choice('=', '+=', '-=', '*=', '/=', '%=', '&=', '|=', '^=', '<<=', '>>=', '+%=', '-%=', '*%=')),
      field('right', $._expression),
    )),

    match_expression: $ => seq(
      'match',
      field('value', $._scrutinee),
      field('body', $.match_block),
    ),

    match_block: $ => seq(
      '{',
      repeat($.match_arm),
      optional(alias($.last_match_arm, $.match_arm)),
      '}',
    ),

    match_arm: $ => seq(
      field('pattern', $._pattern),
      optional($.match_guard),
      '=>',
      choice(
        // `=> {}` is an empty block arm, not an empty initializer.
        prec.dynamic(1, seq(field('value', $.block), optional(','))),
        seq(field('value', $._expression), ','),
      ),
    ),

    // D1107: `if c { a } else { b }` in expression position (a statement-start `if` is the
    // statement); each arm ends in its value, written without `;`.
    if_expression: $ => prec.right(seq(
      'if',
      field('condition', choice($._scrutinee, $.let_condition)),
      field('consequence', $.value_block),
      'else',
      field('alternative', choice($.value_block, $.if_expression)),
    )),

    value_block: $ => seq(
      '{',
      repeat($._statement),
      optional(field('value', $._expression)),
      '}',
    ),

    // L8 (D649): `pattern if cond =>`.
    match_guard: $ => seq('if', field('condition', $._expression)),

    // Tolerate a final expression arm without its comma.
    last_match_arm: $ => seq(
      field('pattern', $._pattern),
      optional($.match_guard),
      '=>',
      field('value', $._expression),
    ),

    // Function expression / closure: `fn(x: i32): i32 { ... }`, `fn(x: i32): i32 => x * 2`
    // (R4d d2: non-capturing); `fn [move r]() { ... }` capture lists are R4d d4.
    closure_expression: $ => prec.right(PREC.closure, seq(
      'fn',
      optional(field('captures', $.capture_list)),
      field('parameters', $.parameter_list),
      optional(seq(':', field('return_type', $._type))),
      optional(field('fails', $.fails_clause)),
      choice(
        field('body', $.block),
        seq('=>', field('value', $._expression)),
      ),
    )),

    capture_list: $ => seq('[', commaSep($.capture), ']'),

    capture: $ => seq(optional('move'), field('name', $.identifier)),

    // ---------------------------------------------------------------- patterns

    _pattern: $ => choice(
      $.wildcard_pattern,
      $.identifier,
      $.variant_pattern,
      $.constructor_pattern,
      $.tuple_pattern,
      $.struct_pattern,
      $.integer_literal,
      $.char_literal,
      $.negative_literal,
      $.range_pattern,
      $.or_pattern,
      $.string_literal,
      $.boolean_literal,
      $.null_literal,
    ),

    wildcard_pattern: _ => '_',

    // Value patterns (R2 step 2, parser.cpp pattern_literal): an optional `-` before a number;
    // `-'a'` is E0003, so it is not accepted here.
    negative_literal: $ => seq('-', $.integer_literal),

    _value_bound: $ => choice($.integer_literal, $.char_literal, $.negative_literal),

    // `'a'..='z'`, `0..=9`, `-5..=-1`; half-open `0..10` (L8, D-C220)
    range_pattern: $ => seq(
      field('low', $._value_bound),
      choice('..=', '..'),
      field('high', $._value_bound),
    ),

    // `1 | 3 | 5..=7`: alternatives over literals / ranges only (D542).
    or_pattern: $ => prec.left(seq($._pattern, '|', $._pattern)),

    // `.quit`, `.resize { width, height }`, `.resize { width: w }`
    variant_pattern: $ => seq(
      '.',
      field('name', $.identifier),
      optional(field('fields', $.field_pattern_list)),
    ),

    tuple_pattern: $ => seq(
      '(',
      $._pattern,
      ',',
      choice(
        seq($.rest_pattern, optional(',')),
        seq($._pattern, repeat(seq(',', $._pattern)), optional(seq(',', optional(seq($.rest_pattern, optional(',')))))),
      ),
      ')',
    ),

    struct_pattern: $ => seq(
      optional(field('type', choice($._type_identifier, $.scoped_type_identifier, $.generic_type))),
      $.field_pattern_list,
    ),

    field_pattern_list: $ => seq(
      '{',
      optional(choice(
        seq($.rest_pattern, optional(',')),
        seq(sep1($.field_pattern, ','), optional(seq(',', optional(seq($.rest_pattern, optional(',')))))),
      )),
      '}',
    ),

    field_pattern: $ => seq(
      field('name', $._field_identifier),
      optional(seq(':', field('pattern', $._pattern))),
    ),

    // `ok(value)`, `err(_)`, `ok()`
    constructor_pattern: $ => seq(
      field('constructor', $.identifier),
      '(',
      commaSep($._pattern),
      ')',
    ),

    // ---------------------------------------------------------------- literals

    // Mirrors lex() in src/parser.cpp: `0x`/`0b` bodies and alphanumeric type suffixes
    // (`0x2a_i32`, `42u8`) belong to the token; the checker validates them.
    integer_literal: _ => token(/[0-9][0-9A-Za-z_]*/),

    // R6a.9f: `c"..."` (CStr) / `w"..."` (WStr) C string literals share the plain form;
    // R6a.9g: so does `b"..."` (a static `Slice<u8>`; `\xNN` is an escape_sequence + content).
    string_literal: $ => seq(
      choice('"', 'c"', 'w"', 'b"'),
      repeat(choice($.string_content, $.escape_sequence)),
      token.immediate('"'),
    ),

    // Raw `"""` text (D561): the opening run of N >= 3 quotes closes at the next run of exactly
    // N; no escapes; may span lines. The token covers N = 3..5 (a regex cannot count N); the
    // compiler checks shape + indentation (E0007).
    raw_string_literal: _ => token(prec(2, choice(
      /"""([^"]|"[^"]|""[^"])*"""/,
      /""""([^"]|"[^"]|""[^"]|"""[^"])*""""/,
      /"""""([^"]|"[^"]|""[^"]|"""[^"]|""""[^"])*"""""/,
    ))),

    // `$"he{name}llo {{x}}"` (string-format.md F0): holes hold any expression, optionally
    // `,alignment` / `:format` (the compiler decides what it supports); `{{` / `}}` are braces.
    interpolated_string_literal: $ => seq(
      '$"',
      repeat(choice(
        $.interpolated_content,
        $.escape_sequence,
        $.brace_escape,
        $.interpolation,
      )),
      token.immediate('"'),
    ),

    interpolated_content: _ => token.immediate(prec(1, /[^"\\{}\r\n]+/)),

    brace_escape: _ => token.immediate(choice('{{', '}}')),

    interpolation: $ => seq(
      token.immediate('{'),
      field('value', $._expression),
      optional(seq(',', field('alignment', seq(optional('-'), $.integer_literal)))),
      optional(seq(':', field('format', $.format_specifier))),
      '}',
    ),

    format_specifier: _ => token.immediate(/[^}"\r\n]+/),

    // `$"""..."""` raw interpolated text: one token here (holes inside are not parsed yet).
    raw_interpolated_string_literal: _ => token(prec(2, choice(
      /\$"""([^"]|"[^"]|""[^"])*"""/,
      /\$""""([^"]|"[^"]|""[^"]|"""[^"])*""""/,
    ))),

    string_content: _ => token.immediate(prec(1, /[^"\\\r\n]+/)),

    escape_sequence: _ => token.immediate(seq(
      '\\',
      choice(/u\{[0-9A-Fa-f]*\}/, /[^\r\n]/),
    )),

    // Mirrors scan_char_literal (src/source.cpp): `'x'`, `b'x'`, `'\n'`, `'\u{1F600}'`, `b'\xFF'`.
    // Validation (empty, several scalars, bad escapes, non-ASCII `b'..'`) is the compiler's job
    // (E0008 / E0009); the token only needs to end at the closing quote.
    char_literal: _ => token(seq(
      optional('b'),
      '\'',
      choice(/[^'\\\r\n]/, seq('\\', choice(/u\{[0-9A-Fa-f]*\}/, /x[0-9A-Fa-f]{2}/, /[^\r\n]/))),
      '\'',
    )),

    boolean_literal: _ => choice('true', 'false'),

    null_literal: _ => 'null',

    // ---------------------------------------------------------------- names

    identifier: _ => /[A-Za-z_][A-Za-z0-9_]*/,

    _type_identifier: $ => alias($.identifier, $.type_identifier),

    _field_identifier: $ => alias($.identifier, $.field_identifier),
  },
});
