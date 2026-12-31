# Query languages

qdb accepts more than one query language. Each one turns its text into the
engine's plan. There are three parts:

- A language: its parser (for SQL also a lexer and an AST, for the s-expression
  notation a printer), under `qdb/lang/<name>/`.
- A translation layer that maps the language's AST to the plan.
- The plan (`qdb/plan/`).

By design a language and the plan do not depend on each other; the translation
layer sits between them. The layer is thick for SQL and thin for the s-expression
notation. The code does not follow this fully yet: the SQL layer lives in
`qdb/plan/`, and the language directories use plan types directly.

- `sql/`: SQL. Today its translation (binding and lowering) lives in
  `qdb/plan/` (`build.cpp`, `sql_lowering.cpp`).
- `sexp/`: the s-expression notation of the plan itself. It parses straight into
  plan operators, and its printer prints the s-expression form of EXPLAIN.

The directory names the category that `ESyntax` already names in the code, and
leaves room for more languages.
