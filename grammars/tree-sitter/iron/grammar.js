// GENERATED at configure time from src/lexer/lexer.c kw_table.
// DO NOT EDIT. Edit src/lexer/lexer.c + this .in template, then run
// scripts/regenerate-grammars.sh. The committed grammar.js is drift-gated
// via CTest test_grammar_keyword_drift_tree_sitter (dual-labelled
// phase-m5-invariant + phase-m1-invariant).
//
// Phase 6 Plan 06-02: full parseable grammar replacing the Plan 06-01 v0.1
// permissive skeleton. Covers 7 declaration kinds (import, object, interface,
// enum, func, method, val/var) + statement / expression / pattern / type
// rules sufficient to parse every tests/integration/*.iron with zero ERROR
// nodes.
//
// NOTE: Iron does NOT have a top-level `impl` declaration. The `impl`
// keyword appears ONLY as a clause inside `object Name impl I1, I2 { ... }`
// (implements list). Methods are declared as `func TypeName.method_name(...)`
// producing an IRON_NODE_METHOD_DECL. This grammar matches the parser's
// iron_parse_decl_impl dispatch in src/parser/parser.c:3217.
//
// Comment syntax (src/lexer/lexer.c iron_lex_line_comment; manual 1.2):
//   //          line comment, to the end of the line; the only form.
//               Documentation is a run of `//` lines directly above a
//               declaration (Go style); the parser attaches it, the tree
//               keeps them as line_comment nodes.
//   //key:value directive comment (no space after `//`, key [a-z][a-z0-9_]*)
//   --  and  /// are still accepted while code migrates to `//`
//               (`iron fmt --migrate-comments`).
//   Iron has NO block comment.
//
// String interpolation (per src/lexer/lexer.c:287 + :350):
//   "hello {name}"     — interpolation with plain double quotes, no $ prefix
//   "literal \{ brace" — backslash-escape to suppress interpolation
//   The lexer emits IRON_TOK_INTERP_STRING as a single token; tree-sitter
//   re-scans internally via its own literal rules.
//
// Match arm syntax (per src/parser/parser.c:1878):
//   pattern -> body     — use '->' (NOT '=>')
//   else    -> body     — wildcard arm
//
// Precedence ranks mirror src/parser/parser.c PREC_* enum (lines 131-145):
//   1  ASSIGN          = / += / -= / *= / /=  (right-associative, lowest)
//   2  IS              is
//   3  OR              or  ||
//   4  AND             and &&
//   5  BIT_OR          |
//   6  BIT_XOR         ^
//   7  BIT_AND         &
//   8  EQUALITY        == !=
//   9  COMPARISON      < > <= >=
//   10 SHIFT           << >>
//   11 TERM            + -
//   12 FACTOR          * / %
//   13 UNARY           - ! ~ not  (right-associative, prefix)
//   14 CALL            . [] ()    (left-associative, suffix/member/call)
//
// Drift-guard (preserved from Plan 06-01): 'and', 'await', 'break', 'comptime', 'continue', 'copy', 'defer', 'drop', 'elif', 'else', 'enum', 'extends', 'extern', 'false', 'for', 'free', 'func', 'heap', 'if', 'impl', 'import', 'in', 'init', 'interface', 'is', 'leak', 'match', 'mut', 'nocopy', 'not', 'null', 'object', 'or', 'parallel', 'patch', 'pool', 'private', 'pub', 'pure', 'readonly', 'return', 'self', 'shared', 'spawn', 'static', 'super', 'threadsafe', 'true', 'try', 'unchecked', 'val', 'var', 'weak', 'while' expands
// to the kw_table keywords at configure time; the _keyword rule below
// still carries it so test_grammar_keyword_drift_tree_sitter remains
// meaningful.

function commaSep(rule)  { return optional(commaSep1(rule)); }
function commaSep1(rule) { return seq(rule, repeat(seq(',', rule))); }

module.exports = grammar({
  name: 'iron',

  extras: $ => [
    /[ \t\r]/,
    /\n/,
    $.line_comment,
    $.doc_comment,
    $.directive_comment,
  ],

  word: $ => $.identifier,

  // No explicit conflicts needed — Iron's structure is LR(1) because braces
  // and the `func` keyword delineate declaration vs expression starts. Any
  // conflict detected by tree-sitter generate should be surfaced for review
  // rather than hidden here.
  conflicts: $ => [
    [$._expression, $.generic_expression],
    [$._expression, $.type_identifier],
    [$._expression, $.generic_expression, $.type_identifier],
    [$.parameter, $.type_identifier],
    [$._handle_type_arguments, $._non_function_type],
    [$._expression, $.reflected_field_type],
    [$.type_identifier, $.reflected_field_type],
    // `[func() -> Int { ... }]`: after `[func()` the brackets may hold a
    // fill's function type or a lambda. parameter_list has the precedence of
    // function_type so both are kept until the `{` of the lambda body.
    [$.parameter_list, $.function_type],
    // `[[func() -> Int]; 3]`: a fill of lists of functions, or a list
    // literal whose element is the list type `[func() -> Int]`.
    [$.function_list_type, $._type],
    // A conditional can be a single match arm. The token after else
    // distinguishes the next arm (->) from the conditional's block ({).
    [$.if_statement],
    [$.comptime_if_statement],
  ],

  // Tokens that look like keywords (`self`, `super`, `true`, `false`, `null`)
  // are reserved by the word token rule + the _keyword alternation.
  supertypes: $ => [
    $._declaration,
    $._statement,
    $._expression,
    $._pattern,
    $._type,
  ],

  rules: {
    // ── Source file ─────────────────────────────────────────────────────
    source_file: $ => repeat($._declaration),

    // D-09: patch_declaration inserted directly after object_declaration
    // (natural object/patch/interface/enum order).
    _declaration: $ => choice(
      $.import_declaration,
      $.object_declaration,
      $.patch_declaration,
      $.interface_declaration,
      $.enum_declaration,
      $.func_declaration,
      $.method_declaration,
      $.extern_func_declaration,
      $.val_declaration,
      $.var_declaration,
      $.test_declaration,
    ),

    // `test "name" { ... }`: run by `iron test`, dropped from other builds.
    // `test` is a keyword only here; elsewhere (`val test = 1`) the word
    // token keeps it an identifier.
    test_declaration: $ => seq(
      'test',
      field('name', $.string_literal),
      field('body', $.block),
    ),

    // Keywords generated from src/lexer/lexer.c kw_table at configure time.
    // 'and', 'await', 'break', 'comptime', 'continue', 'copy', 'defer', 'drop', 'elif', 'else', 'enum', 'extends', 'extern', 'false', 'for', 'free', 'func', 'heap', 'if', 'impl', 'import', 'in', 'init', 'interface', 'is', 'leak', 'match', 'mut', 'nocopy', 'not', 'null', 'object', 'or', 'parallel', 'patch', 'pool', 'private', 'pub', 'pure', 'readonly', 'return', 'self', 'shared', 'spawn', 'static', 'super', 'threadsafe', 'true', 'try', 'unchecked', 'val', 'var', 'weak', 'while' expands to 'and', 'await', ..., 'while'.
    // Present so test_grammar_keyword_drift_tree_sitter has a substitution
    // target even though the full grammar inlines keyword literals in
    // concrete rules.
    _keyword: $ => choice('and', 'await', 'break', 'comptime', 'continue', 'copy', 'defer', 'drop', 'elif', 'else', 'enum', 'extends', 'extern', 'false', 'for', 'free', 'func', 'heap', 'if', 'impl', 'import', 'in', 'init', 'interface', 'is', 'leak', 'match', 'mut', 'nocopy', 'not', 'null', 'object', 'or', 'parallel', 'patch', 'pool', 'private', 'pub', 'pure', 'readonly', 'return', 'self', 'shared', 'spawn', 'static', 'super', 'threadsafe', 'true', 'try', 'unchecked', 'val', 'var', 'weak', 'while'),

    // ── Declarations ───────────────────────────────────────────────────

    // import foo.bar.baz [as Alias]
    import_declaration: $ => seq(
      'import',
      field('path', $.import_path),
      optional(seq('as', field('alias', $.identifier))),
    ),
    import_path: $ => seq($.identifier, repeat(seq('.', $.identifier))),

    // object Name[<GenericParams>] [extends Parent] [impl I1, I2] { val name: T, var name: T }
    // A declaration may have `pub`, `nocopy` or both, in that order
    // (`pub nocopy object`).
    object_declaration: $ => seq(
      optional($.visibility_modifier),
      optional('threadsafe'),
      optional(field('marker', $.nocopy_modifier)),
      'object',
      field('name', $.identifier),
      optional($.generic_params),
      // Retained as an error form so editors can parse the source for E0101.
      optional(seq('extends', field('parent', $.identifier))),
      optional(seq('impl', field('implements',
          seq($.identifier, repeat(seq(',', $.identifier)))))),
      '{',
      repeat($._object_member),
      '}',
    ),

    // D-06: _object_member expanded to include init_declaration and
    // block_method_declaration alongside the pre-v3 field_declaration.
    // Phase 35 GRM-06 (Plan 35-01): drop_block + copy_block added so v4
    // `drop { ... }` / `copy { ... }` hooks inside object bodies parse.
    _object_member: $ => choice(
      $.field_declaration,
      $.init_declaration,
      $.block_method_declaration,
      $.drop_block,
      $.copy_block,
    ),
    // D-19/D-23 (Plan 13-02): optional `pub` prefix on field_declaration so
    // v3 `pub val id: Int` / `pub var health: Int` (per
    // tests/integration/v3_pub_field_synthesis.iron and v3_modifiers.txt
    // Case 1) parses without ERROR nodes. Plan 13-01 omitted this; the
    // visibility_modifier prefix discipline mirrors func_declaration (line
    // 199) and init_declaration (line 291).
    field_declaration: $ => seq(
      optional($.visibility_modifier),
      field('qualifier', choice('val', 'var')),
      field('name', $.identifier),
      optional(seq(':', choice(field('type', $._type), seq('threadsafe', field('type', $._non_function_type))))),
      optional(','),
    ),

    // interface Name { func sig() -> T  func other(p: T) }
    interface_declaration: $ => seq(
      optional($.visibility_modifier),
      optional('threadsafe'),
      'interface',
      field('name', $.identifier),
      '{',
      repeat($.method_signature),
      '}',
    ),

    // Phase 87 IFACE-01/IFACE-03 (Plan 13-03 deviation): interface method
    // signatures accept an optional `readonly`/`pure` tier modifier prefix
    // (parser.c:4501-4525) AND an optional default body `{ ... }` after the
    // return type (parser.c:4554-4560). Surfaced by tests/integration/
    // v3_iface_default_body.iron (`readonly func describe() -> Int { return 42 }`
    // inside an `interface` body) once Plan 13-03 trimmed the integration-corpus
    // skip list. Mirrors the modifier-prefix discipline applied to
    // func_declaration (D-13) and block_method_declaration (D-11).
    method_signature: $ => seq(
      optional(choice($.static_modifier, $.mutation_tier_modifier)),
      'func',
      field('name', $.identifier),
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
      optional(field('body', $.block)),
    ),

    // enum Name[<Generics>] { Variant, Variant(T), Variant(T, U) }
    enum_declaration: $ => seq(
      optional($.visibility_modifier),
      'enum',
      field('name', $.identifier),
      optional($.generic_params),
      '{',
      optional(seq(
        $.enum_variant,
        repeat(seq(',', $.enum_variant)),
        optional(','),
      )),
      '}',
    ),

    enum_variant: $ => seq(
      field('name', $.identifier),
      optional(choice(
        seq(
          '(',
          optional(seq($._type, repeat(seq(',', $._type)), optional(','))),
          ')',
        ),
        seq('=', field('ordinal', $.integer_literal)),
      )),
    ),

    // func [fusible] name[<G>](params) [-> T] { body }
    // Method form: func TypeName.method[<G>](params) [-> T] { body }
    // Array extension: func [T].method(...) { body }
    // D-13: optional(visibility_modifier) + repeat(mutation_tier_modifier)
    // prefix between @fusible and 'func' (e.g. `pub func`, `pure func`,
    // `pub readonly func` at top level — needed by v3 fixtures like
    // v3_pure_method.iron and v3_pub_field_synthesis.iron).
    func_declaration: $ => seq(
      optional($.visibility_modifier),
      optional(seq('@', 'fusible')),
      'func',
      field('name', $.identifier),
      optional($.generic_params),
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
      field('body', $.block),
    ),

    method_declaration: $ => seq(
      optional($.visibility_modifier),
      optional(seq('@', 'fusible')),
      'func',
      choice(
        // Array extension method: func [T].name(...)
        seq('[', field('elem_type', $.identifier), ']', '.'),
        // Type method: func TypeName.name(...)
        seq(field('type_name', $.identifier), '.'),
      ),
      field('name', $.identifier),
      optional($.generic_params),
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
      field('body', $.block),
    ),

    // `pub val` / `pub var` at the top level share a global with the
    // package's other files; the compiler rejects `pub` on a local.
    val_declaration: $ => seq(
      optional($.visibility_modifier),
      'val',
      field('binding', choice($.identifier, $.tuple_binding)),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('value', $._expression))),
    ),

    var_declaration: $ => seq(
      optional($.visibility_modifier),
      'var',
      field('binding', choice($.identifier, '_')),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('value', $._expression))),
    ),

    // Tuple destructure binding: val (x, y) = pair — Phase 59 P01d
    tuple_binding: $ => seq(
      '(',
      choice($.identifier, '_'),
      ',',
      choice($.identifier, '_'),
      repeat(seq(',', choice($.identifier, '_'))),
      optional(','),
      ')',
    ),

    // extern func puts(s: String) -> Int   — no body
    extern_func_declaration: $ => seq(
      optional($.visibility_modifier),
      'extern',
      'func',
      field('name', $.identifier),
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
    ),

    // generic params: [T] or [T, U] or [K: Hashable, V]
    generic_params: $ => seq(
      '[',
      commaSep1(seq($.identifier, optional(seq(':', $.type_identifier)))),
      optional(','),
      ']',
    ),

    parameter_list: $ => prec(4, seq('(', optional(seq(commaSep1($.parameter), optional(','))), ')')),
    parameter: $ => seq(
      optional(field('modifier', $.param_mut_modifier)),
      field('name', $.identifier),
      optional(seq(':', field('type', $._type))),
    ),

    // ── v3 modifier rules (D-01) ────────────────────────────────────────
    // Named modifier rules (not anonymous-inline tokens): GRM-02 highlights
    // queries express modifier capture as `(visibility_modifier) @keyword`
    // and `(mutation_tier_modifier) @keyword.modifier` against the named
    // structural node. `mutation_tier_modifier` accepts both `readonly` and
    // `pure`; multi-tier stacking via repeat(...) at the call site.
    visibility_modifier:    $ => 'pub',
    mutation_tier_modifier: $ => choice('readonly', 'pure'),
    // `static func` in an object, patch or interface body: a function of
    // the type, called as `Type.f()`, with no receiver.
    static_modifier:        $ => 'static',
    param_mut_modifier:     $ => choice('var', 'val'),

    // ── v3 init declaration (D-05) ─────────────────────────────────────
    // init [name](params) { body }   |  pub init(params) { body }
    // Anonymous form: `init(args) { body }` (no name).
    // Named form:     `init zero() { body }`.
    init_declaration: $ => seq(
      optional($.visibility_modifier),
      'init',
      optional(field('name', $.identifier)),
      field('parameters', $.parameter_list),
      field('body', $.block),
    ),

    // ── v3 patch declaration (D-08) ────────────────────────────────────
    // [pub] patch object T [impl I, J] { members }
    // Mirrors object_declaration shape; `target:`
    // field name (not `name:`) because semantically it points at an
    // existing type, not declaring a new one.
    //
    patch_declaration: $ => seq(
      optional($.visibility_modifier),
      'patch',
      'object',
      field('target', $.identifier),
      optional(seq('impl', field('implements',
          seq($.identifier, repeat(seq(',', $.identifier)))))),
      '{',
      repeat($._object_member),
      '}',
    ),

    // ── v3 in-block method declaration (D-11) ──────────────────────────
    // [pub] [readonly] [pure] func name[<G>](params) [-> T] { body }
    // Distinguished from existing top-level `method_declaration` (which
    // carries a `TypeName.` prefix per legacy v2 receiver form): the
    // enclosing object/patch context provides the receiver here.
    block_method_declaration: $ => seq(
      optional($.visibility_modifier),
      optional(choice($.static_modifier, $.mutation_tier_modifier)),
      'func',
      field('name', $.identifier),
      optional($.generic_params),
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
      field('body', $.block),
    ),

    // ── Block & Statements ─────────────────────────────────────────────

    block: $ => seq('{', repeat($._statement), '}'),

    _statement: $ => choice($._non_expression_statement, $.expression_statement),

    _non_expression_statement: $ => choice(
      $.block,
      $.val_declaration,
      $.var_declaration,
      $.assignment_statement,
      $.if_statement,
      $.while_statement,
      $.for_statement,
      $.match_statement,
      $.comptime_for_statement,
      $.comptime_if_statement,
      $.comptime_match_statement,
      $.return_statement,
      $.break_statement,
      $.continue_statement,
      $.defer_statement,
      $.free_statement,
      $.leak_statement,
      $.arena_block,
    ),

    assignment_statement: $ => prec.right(1, seq(
      field('target', $._expression),
      field('op', choice(
        '=', '+=', '-=', '*=', '/=',
        // Phase 59 compound-assign bitwise forms
        '<<=', '>>=', '&=', '|=', '^=',
      )),
      field('value', $._expression),
    )),

    if_statement: $ => seq(
      'if',
      field('condition', $._expression),
      field('consequence', $.block),
      repeat($.elif_clause),
      optional($.else_clause),
    ),
    elif_clause: $ => seq(
      'elif', field('condition', $._expression), field('consequence', $.block),
    ),
    else_clause: $ => seq('else', field('consequence', $.block)),

    while_statement: $ => seq(
      'while', field('condition', $._expression), field('body', $.block),
    ),

    for_statement: $ => seq(
      'for',
      field('variable', choice($.identifier, $.tuple_binding)),
      'in',
      field('iterable', $._expression),
      // `parallel` modifier: `for i in n parallel { ... }` (Phase 49 pfor)
      optional(seq(
        field('modifier', 'parallel'),
        optional(seq('(', field('pool', $._expression), ')')),
      )),
      field('body', $.block),
    ),

    comptime_for_statement: $ => seq(
      'comptime', 'for',
      field('variable', $.identifier),
      'in',
      field('iterable', $.call_expression),
      field('body', $.block),
    ),

    comptime_if_statement: $ => seq(
      'comptime', 'if',
      field('condition', $._expression),
      field('consequence', $.block),
      repeat($.elif_clause),
      optional($.else_clause),
    ),

    comptime_match_statement: $ => seq(
      'comptime', 'match',
      field('subject', $._type),
      '{',
      repeat($.comptime_match_arm),
      optional($.match_else_arm),
      '}',
    ),
    comptime_match_arm: $ => seq(
      field('pattern', $._type),
      '->',
      field('body', $._match_arm_body),
    ),

    match_statement: $ => seq(
      'match',
      field('subject', $._expression),
      '{',
      repeat($.match_arm),
      optional($.match_else_arm),
      '}',
    ),
    // `match` where a value is expected (`val n = match r { ... }`, an
    // argument, an operand, an interpolation; parser.c iron_parse_primary):
    // the same arms as the statement, each ending in its value. A match
    // that starts a statement or an arm body is the statement, as in the
    // parser, so match_statement wins over this rule there (prec -1).
    match_expression: $ => prec(-1, seq(
      'match',
      field('subject', $._expression),
      '{',
      repeat($.match_arm),
      optional($.match_else_arm),
      '}',
    )),
    match_arm: $ => seq(
      field('pattern', $._pattern),
      '->',
      field('body', $._match_arm_body),
    ),
    match_else_arm: $ => seq(
      'else', '->',
      field('body', $._match_arm_body),
    ),
    // iron_parse_stmt takes a single statement after ->. An expression
    // here is the arm's value, without an expression_statement wrapper.
    _match_arm_body: $ => choice($._non_expression_statement, $._expression),

    return_statement: $ => prec.right(seq(
      'return',
      optional(field('value', $._expression)),
    )),

    break_statement: $ => 'break',
    continue_statement: $ => 'continue',

    // defer { block } | defer single_statement (e.g. `defer println(...)`)
    // Phase 35 GRM-06 (Plan 35-01): defer free <expr> form added so the
    // canonical v4 defer-free pattern (`defer free p`) parses as a
    // defer_statement wrapping a free_statement.
    defer_statement: $ => seq('defer', choice(
      $.block,
      $.free_statement,
      $.leak_statement,
      $.assignment_statement,
      $._expression,
    )),

    // Phase 35 GRM-06 (Plan 35-01): free <expr> statement form mirrors
    // parser.c:3008 IRON_TOK_FREE handling. The full free_statement is
    // reachable both bare (`free p`) and inside defer (`defer free p`).
    free_statement: $ => prec.right(seq('free', $._expression)),

    // Phase 35 GRM-06 (Plan 35-01): leak <expr> statement form mirrors
    // parser.c:3018 IRON_TOK_LEAK handling. Iron's `leak` works both as a
    // bare statement (`leak p`) AND as a prefix expression (`val p = leak
    // heap Point(...)`). At statement-position we prefer leak_statement
    // (prec 2) over expression_statement (prec -1) wrapping leak_expression
    // so 4.12-debug-leak/leak_suppresses style fixtures parse as the
    // semantically-correct leak_statement node.
    leak_statement: $ => prec.right(2, seq('leak', $._expression)),

    // Phase 35 GRM-06 (Plan 35-01): in <arena_expr> { ... } block form
    // mirrors parser.c:3032 IRON_TOK_IN statement-position dispatch. The
    // arena expression can be any expression (typically an identifier or
    // member access like `game.frame_arena`).
    arena_block: $ => seq(
      'in',
      field('arena', $._expression),
      field('body', $.block),
    ),

    // Guard expression_statement with low precedence so other statement
    // keywords win in the _statement choice.
    expression_statement: $ => prec(-1, $._expression),

    // ── Expressions ────────────────────────────────────────────────────

    _expression: $ => choice(
      $.binary_expression,
      $.function_list_type,
      $.unary_expression,
      $.is_expression,
      $.call_expression,
      $.member_expression,
      $.reflected_member_expression,
      $.index_expression,
      $.slice_expression,
      $.generic_expression,
      $.parenthesized_expression,
      $.tuple_expression,
      $.array_literal,
      $.fill_expression,
      $.lambda_expression,
      $.heap_expression,
      $.rc_expression,
      $.weak_rc_expression,
      $.comptime_expression,
      $.await_expression,
      $.try_expression,
      $.spawn_expression,
      $.match_expression,
      $.string_literal,
      $.integer_literal,
      $.float_literal,
      $.boolean_literal,
      $.null_literal,
      $.self_expression,
      $.identifier,
    ),

    binary_expression: $ => choice(
      prec.left(3,  seq($._expression, field('op', 'or'),                $._expression)),
      prec.left(4,  seq($._expression, field('op', 'and'),               $._expression)),
      prec.left(5,  seq($._expression, field('op', '|'),                 $._expression)),
      prec.left(6,  seq($._expression, field('op', '^'),                 $._expression)),
      prec.left(7,  seq($._expression, field('op', '&'),                 $._expression)),
      prec.left(8,  seq($._expression, field('op', choice('==', '!=')),  $._expression)),
      prec.left(9,  seq($._expression, field('op', choice('<', '>', '<=', '>=')), $._expression)),
      prec.left(10, seq($._expression, field('op', choice('<<', '>>')),  $._expression)),
      prec.left(11, seq($._expression, field('op', choice('+', '-')),    $._expression)),
      prec.left(12, seq($._expression, field('op', choice('*', '/', '%')), $._expression)),
    ),

    unary_expression: $ => prec.right(13, seq(
      field('op', choice('-', '~', 'not')),
      $._expression,
    )),

    is_expression: $ => prec.left(2, seq(
      $._expression, 'is', field('type', $._type),
    )),

    call_expression: $ => prec.left(14, seq(
      field('function', $._expression),
      '(',
      optional(seq(commaSep1($._expression), optional(','))),
      ')',
    )),

    member_expression: $ => prec.left(14, seq(
      field('object', $._expression),
      '.',
      field('property', choice($.identifier, 'weak', 'shared')),
    )),

    reflected_member_expression: $ => prec.left(14, seq(
      field('object', $._expression),
      '.', '(', field('field', $.identifier), ')',
    )),

    index_expression: $ => prec.left(14, seq(
      field('collection', $._expression),
      '[',
      field('index', $._expression),
      ']',
    )),

    // Type arguments on a name or a method: `Map[String, Int]()`,
    // `List[Int?]()`, `Channel[func(Int) -> Int](4)`, `x.m[*T](p)`.
    // `xs[i]` parses both ways; the index reading wins (dynamic precedence),
    // so this node appears only when the brackets hold something an index
    // cannot (a comma, `?`, an array type, a function type without a body,
    // a pointer type), matching manual section 13.
    generic_expression: $ => choice(
      prec.dynamic(-1, seq(
        field('name', choice($.identifier, $.member_expression)),
        field('type_arguments', $.type_arguments),
      )),
      // Nothing is indexed by a shared or weak handle, so brackets that
      // start with one hold a type (`Box[shared T](v)`), not a shared expression.
      prec.dynamic(1, seq(
        field('name', choice($.identifier, $.member_expression)),
        field('type_arguments', alias($._handle_type_arguments, $.type_arguments)),
      )),
      // A vector or mask type written out (`Simd[UInt8, 16].load(v, 0)`,
      // `Simd[UInt8, 16](1, ..., 16)`): the lane count is an integer. The
      // name is not matched as a keyword, which would take `Simd.concat`;
      // the compiler checks it.
      seq(
        field('name', $.identifier),
        field('type_arguments', alias($._simd_type_arguments, $.type_arguments)),
      ),
    ),
    _simd_type_arguments: $ => seq('[', $._type, ',', $.integer_literal, ']'),
    _handle_type_arguments: $ => seq(
      '[', choice($.rc_type, $.weak_rc_type), repeat(seq(',', $._type)), ']',
    ),
    type_arguments: $ => seq('[', commaSep1($._type), ']'),

    slice_expression: $ => prec.left(14, seq(
      field('collection', $._expression),
      '[',
      optional(field('start', $._expression)),
      '..',
      optional(field('end', $._expression)),
      ']',
    )),

    parenthesized_expression: $ => seq('(', $._expression, ')'),

    // (a, b) or (a, b, c) — arity >= 2 (arity 1 == parenthesized_expression)
    tuple_expression: $ => seq(
      '(', $._expression, ',',
      $._expression,
      repeat(seq(',', $._expression)),
      optional(','), ')',
    ),

    array_literal: $ => seq(
      '[',
      optional(seq($._expression, repeat(seq(',', $._expression)), optional(','))),
      ']',
    ),

    // A fixed-size fill expression: `[T; n]`.
    // The type of a list of functions written where a value goes, to
    // construct one (`[func() -> Int]()`). A `func` in brackets is a
    // lambda only when a body follows its signature.
    function_list_type: $ => seq('[', $.function_type, ']'),

    fill_expression: $ => seq(
      '[', field('element_type', $._type), ';', field('size', $._expression), ']'
    ),

    lambda_expression: $ => seq(
      'func',
      field('parameters', $.parameter_list),
      optional(seq('->', field('return_type', $._type))),
      field('body', $.block),
    ),

    self_expression: $ => 'self',

    // Prefix-keyword expressions — all bind at UNARY precedence (13).
    // Phase 35 GRM-06 (Plan 35-01): heap_expression accepts an optional
    // heap_options clause (`heap(in: arena, allow_drop_skip: true) T(...)`)
    // mirroring parser.c:1499 IRON_TOK_HEAP named-option-list path; bare
    // `heap T(...)` form remains unchanged.
    heap_expression:     $ => prec.right(13, seq(
      'heap',
      optional($.heap_options),
      $._expression,
    )),
    heap_options: $ => seq(
      '(',
      $.heap_option,
      repeat(seq(',', $.heap_option)),
      ')',
    ),
    heap_option: $ => choice(
      seq(field('key', 'in'), ':', field('value', $._expression)),
      seq(field('key', 'allow_drop_skip'), ':',
          field('value', $.boolean_literal)),
    ),
    rc_expression:       $ => prec.right(13, seq('shared',       $._expression)),
    // Phase 35 GRM-06 (Plan 35-01): weak_rc_expression covers both the
    // null form (`weak null`) and the bound form (`weak Foo(...)`);
    // `weak` is a keyword (lexer.c:76 IRON_TOK_WEAK).
    weak_rc_expression:  $ => prec.right(14, seq(
      'weak', $._expression,
    )),
    // NOTE: `leak` lives ONLY at statement position (see leak_statement in
    // _statement choice). Parser.c:3018 IRON_TOK_LEAK is reached exclusively
    // from iron_parse_stmt — there is no leak case in iron_parse_primary, so
    // `val p = leak heap Point(...)` does NOT parse in ironc today (the v4
    // fixtures using that form may rely on a future parser extension or are
    // intentional negatives gated by @expected-pass-after: phase-31). The
    // tree-sitter grammar matches ironc's surface here.
    comptime_expression: $ => prec.right(13, seq('comptime', $._expression)),
    await_expression:    $ => prec.right(13, seq('await',    $._expression)),

    // try expr (#2037): the value of an Ok, or the Err returned to the
    // caller. A prefix operator like `-` and `not`: it takes the postfix
    // chain after it and stops at a binary operator.
    try_expression:      $ => prec.right(13, seq('try',      $._expression)),

    // spawn("name" [, pool]) { body }
    spawn_expression: $ => seq(
      'spawn',
      '(',
      field('name', $.string_literal),
      optional(seq(',', field('pool', $._expression))),
      ')',
      field('body', $.block),
    ),

    // ── Patterns ───────────────────────────────────────────────────────

    _pattern: $ => choice(
      $.literal_pattern,
      $.wildcard_pattern,
      $.variant_pattern,
      $.type_pattern,
      $.identifier_pattern,
      $.constant_pattern,
    ),

    // Bare literals and names keep their own patterns. A prefix, grouping
    // or infix operator makes a constant expression. ironc evaluates it.
    constant_pattern: $ => choice(
      seq($._constant_term, repeat(seq($._constant_op, $._constant_operand))),
      seq($._constant_atom, repeat1(seq($._constant_op, $._constant_operand))),
    ),
    _constant_operand: $ => choice($._constant_atom, $._constant_term),
    _constant_term: $ => choice(
      seq(choice('-', '~'), $._constant_operand),
      seq('(', $._constant_operand, repeat(seq($._constant_op, $._constant_operand)), ')'),
    ),
    _constant_atom: $ => choice($.integer_literal, $.float_literal, $.identifier),
    _constant_op: $ => choice('+', '-', '*', '/', '%', '<<', '>>', '&', '|', '^'),

    // Implementor arm of a type match, `Circle(c) -> ...`, or a payload
    // variant written without its enum name, `Pair(a, b) -> ...`.
    type_pattern: $ => prec(2, seq(
      field('type', $.identifier),
      '(',
      field('binding', choice($.identifier, '_')),
      repeat(seq(',', field('binding', choice($.identifier, '_')))),
      optional(','),
      ')',
    )),

    literal_pattern: $ => choice(
      $.integer_literal, $.float_literal, $.string_literal,
      $.boolean_literal, $.null_literal,
    ),
    wildcard_pattern: $ => '_',
    identifier_pattern: $ => $.identifier,

    // EnumName.Variant or EnumName.Variant(args)
    variant_pattern: $ => prec(1, seq(
      field('enum_name', $.identifier),
      '.',
      field('variant', $.identifier),
      optional(seq(
        '(',
        optional(seq($._pattern, repeat(seq(',', $._pattern)), optional(','))),
        ')',
      )),
    )),

    // ── Types ──────────────────────────────────────────────────────────

    _type: $ => choice($.function_type, $._non_function_type),

    _non_function_type: $ => choice(
      $.array_type,
      $.bounded_vector_type,
      $.tuple_type,
      $.pointer_type,
      $.rc_type,
      $.weak_rc_type,
      $.nullable_type,
      $.generic_type,
      $.reflected_field_type,
      $.type_identifier,
    ),

    type_identifier: $ => $.identifier,

    // `f.type` of a reflected field. After `[` it competes with a member
    // expression (`[E.A]`), so the choice is left to GLR (see conflicts).
    reflected_field_type: $ => seq(
      field('field', $.identifier), '.', 'type',
    ),

    nullable_type: $ => prec(1, seq(choice($.type_identifier, $.generic_type, $.tuple_type), '?')),

    generic_type: $ => prec(2, choice(
      seq($.type_identifier, '[', commaSep1($._type), ']'),
      // As in generic_expression, leave the name to ironc. A keyword
      // here would take the receiver in [Simd.shuffle(...)] (#3755).
      seq($.type_identifier, $._simd_type_arguments),
    )),

    // [T], [T]? or [T; Size] (the parser permits the nullable suffix on
    // every bracketed collection type).
    array_type: $ => prec.right(3, seq(
      '[',
      $._type,
      // Phase 48 layout hints: , layout: soa / , unordered — tolerated.
      repeat(seq(',', choice(
        seq('layout', ':', choice('soa', 'aos')),
        seq('align', ':', choice($.integer_literal, 'cacheline')),
        'unordered',
      ))),
      optional(seq(';', $._expression)),
      ']',
      optional(field('nullable', '?')),
    )),

    // Phase 35 GRM-06 (Plan 35-01): bounded vector type `[T; <=N]` (VEC-01).
    // Distinguished from array_type by the literal `<=` token between `;`
    // and the size expression — tree-sitter's GLR picks the right form by
    // lookahead. Strict form `[T; N]` stays in array_type.
    bounded_vector_type: $ => prec.right(3, seq(
      '[', $._type,
      repeat(seq(',', choice(
        seq('layout', ':', choice('soa', 'aos')),
        seq('align', ':', choice($.integer_literal, 'cacheline')),
        'unordered',
      ))),
      ';', '<=', $._expression, ']',
      optional(field('nullable', '?')),
    )),

    pointer_type: $ => prec.right(seq(
      optional(field('nullable', '?')),
      '*',
      optional(field('regime', 'unchecked')),
      $._type,
    )),

    // Phase 35 GRM-06 (Plan 35-01) [Rule 2 - Missing Critical]: rc_type and
    // weak_rc_type — type-position counterparts to rc_expression /
    // weak_rc_expression. Real v4 fixtures bind `weak Foo` as a type
    // (`var observer: weak Foo = weak null`); without these rules the
    // type annotation would surface as an ERROR node. `shared T` and `weak T`
    // are surface aliases for ownership-flavored references to T.
    rc_type:      $ => prec.right(seq('shared',   $._type)),
    weak_rc_type: $ => prec.right(1, seq('weak', $._type)),

    // Phase 35 GRM-06 (Plan 35-01): nocopy_modifier — a one-token marker
    // that may prefix an object_declaration or patch_declaration (`nocopy
    // object FileHandle { ... }`). Reserved as IRON_TOK_NOCOPY since
    // Phase 16 (lexer.c:55). Modeled as a named rule (not an inline token)
    // so downstream tree-queries can target the marker structurally.
    nocopy_modifier: $ => 'nocopy',

    // Phase 35 GRM-06 (Plan 35-01): drop_block / copy_block — destructor +
    // copy hooks inside an object/patch body (DROP-01 / COPY-01).
    //   drop { println("free: {self.name}") }
    //   copy { val dummy = 0 }
    // Both reuse the existing $.block rule for the body.
    drop_block: $ => seq('drop', field('body', $.block)),
    copy_block: $ => seq('copy', field('body', $.block)),

    // func(T, U) -> R
    function_type: $ => prec.right(4, seq(
      optional('threadsafe'), 'func', optional(seq('(',
        optional(seq($._type, repeat(seq(',', $._type)))),
      ')')),
      '->', $._type,
    )),

    // (T, U)  — tuple type, arity >= 2
    tuple_type: $ => prec(5, seq(
      '(', $._type, ',', $._type,
      repeat(seq(',', $._type)),
      ')',
    )),

    // ── Literals ───────────────────────────────────────────────────────

    integer_literal: $ => token(choice(
      /0[xX][0-9a-fA-F]+/,  // hex
      /0[bB][01]+/,         // binary
      /[0-9][0-9]*/,        // decimal
    )),

    float_literal: $ => token(choice(
      /[0-9]+[eE][+-]?[0-9]+/,
      /[0-9][0-9]*\.[0-9][0-9]*[eE][+-]?[0-9]+/,
      /[0-9][0-9]*\.[0-9][0-9]*/,
    )),

    boolean_literal: $ => choice('true', 'false'),
    null_literal: $ => 'null',

    // Strings. The lexer emits IRON_TOK_INTERP_STRING as one token whenever
    // it sees an unescaped '{' inside the quotes; tree-sitter has its own
    // scanner so we model strings as a single `string_literal` rule whose
    // interior may contain interpolations. The `interpolated_string` wrapper
    // rule (used by folds.scm + highlights.scm) is an alias that fires when
    // at least one `interpolation` child is present — that distinction is
    // not encoded in the grammar (tree-sitter does not support optional-
    // marker choice rules without conflicts) but downstream queries can
    // match `(string_literal (interpolation))` for the interpolated shape.
    string_literal: $ => choice(
      seq('"', repeat(choice($._string_body, $.escape_sequence, $.interpolation)), '"'),
      // In an interpolation the lexer also accepts a string between
      // two \" delimiters. Its closing delimiter is not an escape (#1650).
      seq('\\"', repeat(choice($._string_body, $.interpolation,
        alias($._nested_escape, $.escape_sequence))), '\\"'),
      seq('"""', repeat(choice(
        $._string_body, $.escape_sequence, $.interpolation,
        token.immediate('"'), token.immediate('""'),
      )), '"""'),
    ),

    // A `}` inside a string is text (`"}"` in an interpolation, #382).
    _string_body: $ => token.immediate(prec(1, /[^"\\{]+/)),
    _nested_escape: $ => token.immediate(/\\(u\{[0-9a-fA-F]{1,6}\}|x[0-9a-fA-F]{2}|[0-9A-Za-z\\{}])/),

    interpolation: $ => seq('{', $._expression, '}'),

    // Iron's lexer decodes \n \t \\ \" \{ \} \u{HEX} and keeps any other
    // backslash pair as written (`"\0"`), so every pair is one token here.
    escape_sequence: $ => token.immediate(/\\(u\{[0-9a-fA-F]{1,6}\}|x[0-9a-fA-F]{2}|[0-9A-Za-z"\\{}])/),

    // NOTE: interpolated strings appear in the parse tree as
    // (string_literal (interpolation ...)) — queries/highlights.scm + folds.scm
    // target that shape rather than a dedicated `interpolated_string` node.

    // ── Comments (extras) ──────────────────────────────────────────────

    // The three comment tokens share lexical precedence 0, below the
    // string body (1), so `"//"`, `"--"` and `"///"` inside a string stay
    // string text. Between themselves the longest match decides: the
    // `//` alternative of line_comment never takes a third `/` or the
    // `key:` of a directive, so `///...` lexes as doc_comment and
    // `//key:value` as directive_comment.

    // Line comment: `// ...` (or the transitional `-- ...`) to end of line.
    line_comment: $ => token(choice(
      seq('//', optional(choice(
        seq(/[^a-z\/\n]/, /[^\n]*/),
        seq(/[a-z][a-z0-9_]*/, optional(seq(/[^a-z0-9_:\n]/, /[^\n]*/))),
      ))),
      seq('--', /[^\n]*/),
    )),

    // Transitional doc comment: `/// ...` to end of line; `//` lines above a
    // declaration are its documentation too.
    doc_comment: $ => token(seq('///', /[^\n]*/)),

    // Directive comment: `//key:value` (Go's `//go:embed` style), e.g.
    // `//json:id` or the compiler hint `//iron:fusible`.
    directive_comment: $ => token(seq('//', /[a-z][a-z0-9_]*:[^\n]*/)),

    // ── Identifiers ────────────────────────────────────────────────────
    // word: $ => $.identifier above routes reserved-keyword matching into
    // this rule; keyword literals ('func', 'object', ...) take precedence
    // over the identifier regex.
    identifier: $ => /[A-Za-z_][A-Za-z0-9_]*/,
  },
});
