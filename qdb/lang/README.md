# Query languages

qdb accepts more than one query language. Each one turns its text into the
engine's plan.

- `sql/`: SQL. The lexer, parser, AST and printer live here. Binding and
  lowering to plan operators are still in `qdb/plan/` (`build.cpp`,
  `sql_lowering.cpp`).
- `sexp/`: the s-expression notation of the plan itself. It parses straight into
  plan operators, and the same printer prints EXPLAIN output.

The directory names the category that `ESyntax` already names in the code, and
leaves room for more languages.

The intended direction of dependencies is that languages depend on the plan and
the plan does not depend on any language. This is a goal, not the current state:
`qdb/plan/` still includes the SQL AST.
