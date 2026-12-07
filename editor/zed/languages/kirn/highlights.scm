; Keep this file byte-for-byte aligned with the shared Tree-sitter queries.
[(function_definition name: (identifier)) (struct_definition (identifier))
 (enum_definition (identifier)) (trait_definition (identifier))
 (class_definition (identifier))] @type

(function_definition "fn" @keyword)
["if" "elif" "else" "while" "for" "in" "return" "break" "continue"
 "match" "case" "try" "catch" "struct" "enum" "trait" "impl" "import"
 "export" "pub" "defer" "spawn" "unsafe" "async" "await"] @keyword

(comment) @comment
(identifier) @variable
(number) @number
(character) @string
(string) @string
(f_string) @string
(interpolation) @embedded
((literal) "true" @constant)
((literal) "false" @constant)
((literal) "none" @constant)
((literal) "None" @constant)
(member_expression property: (identifier) @property)
