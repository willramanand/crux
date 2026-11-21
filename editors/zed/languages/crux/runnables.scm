; Run button beside the free `fn main` (D265); tasks.json offers `crux run` / `crux test` for the tag.
(
  (function_declaration
    !receiver
    name: (identifier) @run @_name
    (#eq? @_name "main")) @_crux-main
  (#set! tag crux-main)
)
