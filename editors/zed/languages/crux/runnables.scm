; Run button beside the free `fn main` (D265); tasks.json offers `crux run` / `crux test` for the tag.
(
  (function_declaration
    !receiver
    name: (identifier) @run @_name
    (#eq? @_name "main")) @_crux-main
  (#set! tag crux-main)
)

; L3: a run button beside each `test "name"`; the task runs `crux test <name>` (D-C227).
(
  (test_declaration
    "test" @run
    name: (string_literal (string_content) @crux_test_name)) @_crux-test
  (#set! tag crux-test)
)
