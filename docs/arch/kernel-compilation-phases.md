# Kernel compilation phases

Status: Implemented.

Kernel handling is split into generation and finalization. Operators emit the
same oz-lang programs for LLVM, the Qumir VM, and browser WebAssembly; the target
is selected after generation.

```
logical plan
  │  physical compilation (AST level)
  ▼
TLoweredPlan  =  TTaskGraph + Kernels: every kernel as TGeneratedKernel
                 (program ASTs, named entries, and bindings; not compiled)
  │  machine finalization (the ONLY fork)
  ├── FinalizeKernels     → deduplicate + fuse all ASTs, prepare one LLVM
  │                          module or VM program, fill every kernel's slot
  └── WasmFinalizeKernels → use the same deduplication/fusion, compile one
                             query-level wasm64 module, publish its entrypoint
                             mapping and base64 artifact
```

## Expression types

Expressions have two levels of types. The upper one is SQL's: `TExprTypes` knows
`Nullable`, DECIMAL, REAL and dates. The lower one is Qumir's: it types the tree a
kernel is built from, whose operations take only plain values. The expansion
(`ExpandKernelExpr`) stands between them when a kernel is generated. The SQL type of
an expression is inferred once, over the plan tree, and the expansion only reads it
to spell out what it means: an operation on a `Nullable` becomes a guard on `Valid`
around the operation on `Value`, a DECIMAL its unscaled integer with the scale as an
argument of the calls, REAL beside another number a cast to DOUBLE, a date its
integer. The SQL types go no lower because an oz-lang function over `Nullable` or
DECIMAL would need an instance for every combination of operand types, and the code
of the kernels would grow with them.

## Generation

Every operator's kernels go through `TKernelCompiler::EmitKernel`: build the
program AST, create an empty `TKernelSlot`, append the `TGeneratedKernel` to
`TKernelCompilerOptions::Sink`, and — only when `BindNow` (the default, used by
direct callers such as unit tests) — finalize immediately for the chosen
backend. The returned dispatches are closures over the slot, so filling one slot
late-binds every copy of the dispatch, including those already captured in
per-partition scheduler states.

Kernels per operator:
- filter / project: one kernel, with `Storage` holding the literal strings the
  AST points into.
- sort: one program per sort or top-sort stage.
- aggregate: one program per aggregate stage.
- join: one program with dispatch and materialization entries, sharing
  probe/insert/finalization helpers; a separate hash kernel supports repartition.
- runtime filters: one `runtime-filter` kernel per query, shared by all
  filters, with the entries `rf_build`, `rf_publish`, `rf_probe` and `rf_insert`.

Lowering creates compilers via
`KernelOptions(stage, execStageId)`: `Sink = &TLoweredPlan::Kernels`,
`BindNow = false`, `ExecStageId` is the stable association with the executable
stage, and `Stage` is a deterministic `exec:<id>:<kind>` diagnostic label. No
operator pointer, debug label, or target is an identity in this phase.

## Finalization

- LLVM: `FinalizeKernels` with the LLVM backend — deduplicate kernels by
  AST + entrypoints, build one `TFusedProgram`, compile it through one
  `TLLVMRunner`, then fill every `Slot->Fns` in original entrypoint order. All
  slots retain the runner (and cached-JIT lifetime when enabled). Idempotent.
  `RunPlanIntoSink` always finalizes before scheduling; cli.cpp finalizes
  earlier so the reported query time excludes kernel compilation.
- VM: the same finalizer deduplicates and fuses the same ASTs, lowers them to
  Qumir IR, and prepares reachable bytecode before scheduling. Slots retain the
  prepared program and its entries. The experimental VM backend executes
  generated computation through the interpreter; LLVM remains the default.
  External modules that require linked LLVM bitcode or native code are rejected
  before their compilation begins.
- TPDE (experimental, `QDB_ENABLE_TPDE` builds): the same finalizer and the same
  runner, but the native code comes from the TPDE backend of Qumir instead of
  the LLVM JIT code generator. There is no persistent JIT object cache.
- Wasm: `WasmFinalizeKernels`  — register an `ast` artifact
  per exported kernel, apply the same deduplication and `BuildFusedProgram`, and
  compile one query-level module through `CompileKernelAstToWasm` with
  `TargetTriple=wasm64-unknown-unknown`, linked by `wasm-ld -mwasm64`
  (`wasm32-unknown-unknown` when the request asks for 32-bit pointers). The
  exporter records fused entrypoint names per `ExecStageId`; slots stay unbound
  and the exporter never executes the native graph.

All targets share source-module composition, name resolution, and oz-lang
transforms. LLVM and WebAssembly then use the LLVM runner; the VM lowers the
transformed program to Qumir IR. The browser runtime instantiates
WebAssembly Memory64, matching the kernel ABI's 8-byte pointers; for browsers
without Memory64 the exporter can emit a wasm32 module with 4-byte pointers and
linear memory capped at 4 GiB.

Compilation fusion does not imply a single row loop through the whole query. A VM program is
shared prepared code; each worker's execution context lazily owns its separate
interpreter registers and stack. A migrating task uses the next worker's
interpreter while retaining the same task heap. The scoped scheduler context
selects both resources at a kernel call; dispatch closures retain neither.
VM externs use the same tracked allocator as LLVM, so intermediate frees and
detached output ownership follow the same lifetime rules on both backends.

For the query-compilation motivation, see Neumann's [Efficiently Compiling
Efficient Query Plans for Modern Hardware (PVLDB 2011)](https://www.vldb.org/pvldb/vol4/p539-neumann.pdf).
QDB specializes computation through oz-lang while scheduling tasks explicitly.
