# Project principles

These principles guide design and implementation decisions in QumirDB.

1. **A database at the forefront of the field.** QumirDB draws on modern
   database ideas. Beauty, clarity, and coherence of code and architecture
   are the project's highest priority.

2. **All computation in [oz-lang](https://github.com/QumirLabs/qumir/blob/master/docs/arch/core-lang.md).**
   Operator computation is expressed in oz-lang and executed through a
   pipeline compiled by the JIT.

3. **A pipeline split into operators and tasks.** Explicit execution
   boundaries and data exchange contracts provide the foundation for
   distributed execution across threads, processes, and nodes.

4. **Complex analytical queries.** The engine is designed for joins across
   many tables, complex join conditions, and correlated subqueries.

5. **Speed throughout query processing.** Optimize planning, compilation,
   and execution. Confirm improvements with measurements while preserving
   code and architecture quality.

See [how QumirDB works](how-it-works.md) and the
[architecture docs](arch/README.md) for how the engine follows them.
