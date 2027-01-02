# Iron Compiler Architecture

This document describes the internal architecture of the Iron compiler. Iron compiles source code to C, then invokes clang (or gcc) to produce native binaries. The compiler is written in C (C17).

## Pipeline Overview

```
Iron Source (.iron)
       |
       v
  [1. Lexer]          src/lexer/
       |
       v
  [2. Parser]         src/parser/
       |
       v
  [3. Analyzer]       src/analyzer/
       |
       v
  [4. HIR Lowering]   src/hir/hir_lower.c
       |
       v
  [5. HIR-to-LIR]     src/hir/hir_to_lir.c
       |
       v
  [6. LIR Optimizer]  src/lir/lir_optimize.c
       |
       v
  [7. C Emission]     src/lir/emit_c.c
       |
       v
  [8. clang/gcc]
       |
       v
  Native Binary
```

Each stage has its own data structures, arena allocator, and validation. Errors at any stage halt the pipeline and produce Rust-style diagnostics with source snippets and suggestions.

---

## Stage 1: Lexer

**Directory:** `src/lexer/`
**Files:** `lexer.h`, `lexer.c`
**Input:** Raw source text (char*)
**Output:** Array of `Iron_Token`

Tokenizes Iron source into a flat token array. Handles all keywords, operators, literals (int, float, string with interpolation markers, bool), delimiters, and comments. Every token carries an `Iron_Span` (file, line, column, length) for diagnostics.

Errors (unterminated strings, invalid characters) are reported with exact source locations. Multiple errors can be reported in a single pass.

---

## Stage 2: Parser

**Directory:** `src/parser/`
**Files:** `parser.h`, `parser.c`, `ast.h`, `ast.c`, `printer.h`, `printer.c`
**Input:** Token array
**Output:** `Iron_Node*` (AST root, typically an `Iron_Program`)

Recursive descent parser producing a complete abstract syntax tree. Every AST node carries a source span. The parser supports error recovery via `ErrorNode` insertion, allowing multiple syntax errors to be reported without cascading.

The AST preserves source structure exactly: if/elif/else chains, for-range loops, match arms, string interpolation, compound assignment operators, etc. No desugaring happens at this stage.

**Key types:**
- `Iron_NodeKind` enum with ~60 variants covering all language constructs
- `Iron_Node` tagged union with per-kind data structs
- `Iron_Program` top-level node containing type declarations, externs, and function definitions

---

## Stage 3: Semantic Analyzer

**Directory:** `src/analyzer/`
**Files:** `analyzer.h/.c`, `resolve.h/.c`, `typecheck.h/.c`, `scope.h/.c`, `escape.h/.c`, `concurrency.h/.c`, `types.h/.c`
**Input:** AST (`Iron_Program*`)
**Output:** Annotated AST (same tree, with resolved types, scopes, and analysis results)

Multi-pass analysis that annotates the AST in place:

1. **Name resolution** (`resolve.c`): Resolves all identifiers to their declarations. Builds scope tree with parent/child relationships. Detects undeclared variables, duplicate declarations.

2. **Type checking** (`typecheck.c`): Infers and validates types for every expression. Checks function call argument counts and types. Validates operator compatibility. Resolves generic type instantiation.

3. **Escape analysis** (`escape.c`): Determines which heap allocations escape their defining scope. Non-escaping allocations get automatic `free` insertion. Marks `auto_free` flags on allocations.

4. **Concurrency checking** (`concurrency.c`): Validates that `parallel for` bodies don't mutate outer non-mutex variables. Checks spawn/await patterns. `guard_rules.c` then checks where a lock guard is held (`E0386`) and that a lock is not taken while a guard of it is held (`E0387`).

5. **Borrow checking** (`borrow.c`, `borrow_config.c`): Stamps every function, method, test block and global initializer as verified, vouched, unverified or foreign. It runs on every build; the enforcement setting (`//iron:borrow`, `//iron:noborrow`, `borrow_check` in `iron.toml`, `--borrow-check`, and otherwise `on`: `IRON_BORROW_DEFAULT`) only decides whether a rule violation is reported as an error. The rules that follow values through a function run on a shared dataflow engine over the typed AST (`borrow_flow.c`: forward analysis with joins and loop fixed points, liveness, places). `borrow_loans.c` holds the loan model (which bindings borrow from which storage, and where that storage ends) and rule B1 on it. A call is read through the callee's summary (`borrow_summary.c`: declared with `//iron:summary`, which only the standard library and library stubs may write, or inferred): `borrow_infer.c` runs the same loan analysis over every function with a body, with the parameters as origins, as a whole-program fixed point over the call graph (callees first, callers again when a summary grows, an interface signature as the join of its implementors). `borrow_callorder.c` adds, for a parameter that holds a function, whether the body may call it and what it may use afterwards. The design is in `docs/plans/2026-12-05-borrow-checker-design.md`.

   B3 (`borrow_structural.c`), B4 (long-lived places, in `borrow_loans.c`) and the thread rules B7 (`borrow_threads.c`) are further rules on the same pass. B7 looks at each `spawn` body and parallel `for`: what the task captures and what is sent on a channel must be sendable by type (`E0379`), and a global may not be written by a task, or read when some function writes it, either in the task's body or through a call, which is read from the set of globals in the callee's summary (`E0380`). After the rules, `borrow_reach.c` computes which verified functions are fully verified (nothing they can reach through calls is unverified) and reports `E0381` for strict code; `borrow_stub.c` writes each public function's stamp and inferred summary into a library's `.iron-stub` and reads them back in a consumer. `borrow_contract.c` reads and writes a package's `iron.borrow`, the committed contract of each public function in the same syntax: a call from outside the function's package (or file, with `contracts = "files"`) reads the contract instead of the inferred summary (`iron_borrow_summaries_set_caller` tells the summary table where the body being read is), and a body that goes beyond its contract is `E0390` at the function. What a verified stamp guarantees, and which part keeps it, is in `docs/dev/BORROW-CHECK.md`. In the editor the same pass feeds the diagnostics (the second location of a violation as related information), the stamp and summary shown in a function's hover, and the quick fix for `E0374`.

   Results are cached per function (`borrow_cache.c`). A function's key covers its tokens (a hash the parser records on the declaration, comments and layout left out), the resolved types and type facts it reads, the signature and the declared or inferred summary of every function it names, the stamp of every function it calls and, for a function that starts a task, every write of a global in the program; functions are taken callees first, mutually recursive ones as a group, so an edit that leaves a function's stamp and summary unchanged re-analyzes nothing else. What is stored is the list of violations, replayed under the current enforcement. A package keeps one table file under `target/.iron-cache/borrow/` (written to a temporary file and renamed), a single file given to `ironc` keeps nothing, a program of fewer than `IRON_BORROW_CACHE_MIN_FUNCS` (64) functions keeps none either (making the keys and reading and writing the file cost more than its rules do; the tests of the cache set the environment variable of that name to 0), and the language server keeps the table in memory. A rule that changes must bump `IRON_BORROW_RULES_VERSION`.
   `ironc check` in a package uses another table in its place (`check_reuse.c`, `check-v1.bin` in the same directory): a set of keys, each saying that the passes after type checking that look at one function at a time (`iron_check_reuse_skip` in their loops) had nothing to report about a function with that key. The key is made from the text alone, before anything is resolved, from what the parser noted of each top-level declaration (`parser/decl_text.h`): a word stands for every declaration of that name, and the declarations it leads to are followed, bodies included. The header lists what else is in the key. A pass that starts to read something which the text of a function does not lead to must add it there; `tests/integration/check_reuse_edits.py` compares checks with and without the table after random edits, `check_reuse_parts.py` takes each part of the key away (`ironc_reuse_mutant`) and fails when no edit notices, so a new part comes with a pair of programs in `check_reuse_probes.py`, and `IRON_CHECK_REUSE=verify` looks at every function and fails if one that would have been left out has something to say.
   The check of a package whose last check found nothing goes further (`check_ifaces.c`, `ifaces-v1.bin` in the same directory): it analyzes a slice of the program, the files that changed in full and of the others only the interfaces the changed files lead to by name. The interface of a declaration is what the `.iron-stub` of a library says of it: the text with the body of each function cut out, and the hint lines of `borrow_stub.c` above it. A slice is told apart from a program that uses a library (`iron_origin_set_slice`, `hir/stdlib_origin.h`): its `.iron-stub` files are the package's own, so they are user code for every message, the names in their lines are the program's, and what they state covers the whole program. When a changed file gets another interface, the files that use it join and the slice is analyzed again. The only answers taken from a slice are that there is nothing to report, and errors of the type checker on a short list, in code that is in full in the slice (`reports_hold`): they stand on declarations, which an interface has as they are written. Anything else, a rule of the borrow checker or an undefined name among it, and everything the header lists that a slice cannot answer for, ends in the check of the whole program. So a rule that starts to read something of another function which is not in its hint lines, or that asks something of every function of the program, must either state it there or make `check_ifaces.c` check the whole program. An unused import (W0611) is such a question: the resolver says nothing about it in a slice, the kept entry of each file says which library modules it uses, and only an import that no file uses leads to the whole program. `tests/integration/check_ifaces_edits.py` compares the two after random edits of programs cut into files, and with `IRON_CHECK_IFACES=verify` the interfaces a slice gives with those of the whole program; `check_ifaces_parts.py` takes away each thing a slice stands on.

6. **Effects and capabilities** (`effects.c`, `caps.c`): One fixed point over the call graph that the borrow check resolves (`iron_borrow_call_target`, so method, interface and implicit block calls are the same edges). Each function gets a bitmask: the capabilities of section 5.11 of the manual (`io`, `net`, `spawn`, `time`, `random`, `ffi`, `panic`) plus an internal global-write bit. Leaves are the standard library's runtime functions (their `//iron:caps`), builtins, `spawn`/parallel `for`, `extern func` (every capability) and library stub functions (their `//iron:caps`, every capability for a stub of format 4 or earlier); a worklist pushes each change to the callers and remembers, per capability, the edge that first brought it in, which is how `E0384` names the chain of calls. The same masks decide the `pure` and `readonly` checks (`E0242`, `E0278`). The bound of a function is its own hint, its object's, or the package's `caps` (`--caps`, `--caps-path`, written by `iron` from `iron.toml`). The pass is flow-insensitive and costs one visit of each function body plus the propagation, so it runs on every build and is not cached; `IRON_CAPS_AUDIT=1` makes it report each standard library runtime function that declares no capabilities.

**Also includes:**
- `Iron_Type` system (`types.h/.c`): Int, Float, Bool, String, Array, Object, Nullable, RC, Function types. Reused by all downstream stages.
- Comptime evaluation (`src/comptime/comptime.c`): Evaluates `comptime` expressions at compile time (arithmetic, string operations, `read_file`).

---

## Stage 4: High IR (HIR) Lowering

**Directory:** `src/hir/`
**Files:** `hir.h`, `hir.c`, `hir_lower.h`, `hir_lower.c`, `hir_print.c`, `hir_verify.c`
**Input:** Annotated AST
**Output:** `IronHIR_Module` (structured, language-level IR)

The HIR is a cleaned-up version of the AST designed to be the input for LIR construction. It preserves Iron's high-level semantics while applying light desugaring.

### HIR Design

**Two node kinds:**
- `IronHIR_Stmt` (13 kinds): let, assign, if/else, for, while, match, return, defer, block, expr_stmt, spawn_stmt, break, continue
- `IronHIR_Expr` (28 kinds): binop, unop, call, method_call, field_access, index_access, literal (int/float/bool/string/null), ident, construct, array_lit, closure, cast, slice, spawn, parallel_for, await, is_null, is_not_null, func_ref, interp_string, range, and more

**Key properties:**
- **Structured control flow**: if/else, for, while, match are tree nodes (not CFG basic blocks)
- **Named variables**: `IronHIR_VarId` with a `name_table` mapping IDs to source names
- **Lexical scopes**: Each `IronHIR_Block` creates a new scope; let bindings are visible to subsequent statements in the same block and nested blocks
- **Defer preserved**: Defer remains a statement node (not inlined at exit points)
- **Functions only**: `IronHIR_Module` holds `IronHIR_Func` nodes. Type declarations and externs stay on the LIR module since they don't benefit from high-level representation.

### Desugaring (AST to HIR)

Four transformations happen during HIR lowering:

1. **String interpolation** to concat calls: `"hello {name}"` becomes a series of `to_string` + concatenation expressions
2. **For-range** to while: `for i in range(n)` becomes `{ var i = 0; while i < n { ...; i = i + 1 } }`
3. **Elif chains** to nested if-in-else: `if A {} elif B {} else {}` becomes `if A {} else { if B {} else {} }`
4. **Compound assignment** to binop+assign: `x += 1` becomes `x = x + 1`

### HIR Tools

- **Printer** (`hir_print.c`): Produces an indented tree dump showing the AST shape. Types shown on declarations only. 2-space indentation per nesting level.
- **Verifier** (`hir_verify.c`): Validates structural integrity, scope nesting (every variable use resolves to a visible let binding), and type consistency (binop operand compatibility, call argument count). Collects all errors without early exit.

---

## Stage 5: HIR-to-LIR Lowering

**Directory:** `src/hir/`
**Files:** `hir_to_lir.h`, `hir_to_lir.c`
**Input:** `IronHIR_Module`
**Output:** `IronLIR_Module` (SSA-form, CFG-based IR)

Transforms the structured HIR tree into the flat, SSA-form Lower IR. This is the most complex transformation in the compiler.

### Three-Pass Algorithm

**Pass 1: Flatten to pre-SSA CFG**
Walk the HIR tree and create LIR basic blocks. Structured control flow is flattened:
- `if/else` becomes: condition block, then block, else block, merge block with conditional branch
- `while` becomes: header block (with condition), body block, exit block, back-edge from body to header
- `match` becomes: switch instruction with case blocks and merge block
- Variables become `ALLOCA` + `STORE`/`LOAD` sequences (not yet SSA)
- Defer creates dedicated cleanup blocks (not inlined at every exit point)

**Between pass 1 and pass 2: the move of a kept copy (`src/lir/keep_move.c`, #2034)**
A function that keeps a parameter copies it (`self.rows.push(r.copy())`). In an optimized build, where a caller passes a temporary or a local it does not use again, the pass lowers the callee a second time as an owning form `f__own<mask>` with the same C signature, in which the last copy of the parameter takes the value as it is, and points the call at it. A function that passes such a parameter on to another function that keeps it gets an owning form too, whose call goes to the owning form of the next. The caller's slot and the callee's slot of the value are cleared, so the drops that were there free nothing; no drop is removed. Where the value is taken, the glue `$adopt` gives every list in it the room of a copy (`capacity = count`, #2315), so a push that would stop the program on the copy stops it on the value handed over. It is limited to types whose copy and drop run no code of the program and to direct calls, and changes no program's output. `IRON_LIR_SKIP=keepmove` leaves it out and `IRON_KEEP_MOVE_REPORT=1|2` reports what it did. The conditions and the argument for them are in `docs/dev/KEEP-MOVE.md`.

**Pass 2: SSA Construction**
Classic dominance-frontier phi placement:
1. Rebuild CFG edges from terminators
2. Compute dominator tree (iterative Cooper-Harvey-Kennedy algorithm)
3. Compute dominance frontiers
4. Insert phi nodes at dominance frontiers for each variable
5. Rename variables to SSA form

**Pass 3: Type Registration**
Register type declarations (objects, enums, interfaces, externs) from the AST program onto the LIR module. These bypass the HIR since they're declarative, not behavioral.

---

## Stage 6: LIR (Lower IR)

**Directory:** `src/lir/`
**Files:** `lir.h`, `lir.c`, `lir_optimize.h`, `lir_optimize.c`, `print.h`, `print.c`, `verify.h`, `verify.c`
**Input:** `IronLIR_Module` from HIR-to-LIR lowering
**Output:** Optimized `IronLIR_Module`

The LIR is a mid-level SSA-form IR with basic blocks and a flat instruction set. It is the representation that optimization passes operate on.

### LIR Structure

- **Module** (`IronLIR_Module`): Type declarations (objects, enums, interfaces), extern declarations, functions, monomorphization registry
- **Function** (`IronLIR_Func`): Parameters with types, return type, array of basic blocks, value table (ValueId to instruction lookup)
- **Block** (`IronLIR_Block`): Array of instructions, CFG edges (predecessors/successors), Braun SSA state
- **Instruction** (`IronLIR_Instr`): Tagged union with 37 instruction kinds, each producing a `IronLIR_ValueId` (uint32_t, 0 = invalid)

### Instruction Set (37 kinds)

| Category | Instructions |
|----------|-------------|
| Constants | CONST_INT, CONST_FLOAT, CONST_BOOL, CONST_STRING, CONST_NULL |
| Arithmetic | ADD, SUB, MUL, DIV, MOD |
| Comparison | EQ, NEQ, LT, LTE, GT, GTE |
| Logical | AND, OR |
| Unary | NEG, NOT |
| Memory | ALLOCA, LOAD, STORE |
| Field/Index | GET_FIELD, SET_FIELD, GET_INDEX, SET_INDEX |
| Control Flow | JUMP, BRANCH, SWITCH, RETURN |
| High-Level | CALL, CAST, CONSTRUCT, ARRAY_LIT, SLICE, IS_NULL, IS_NOT_NULL |
| Memory Mgmt | HEAP_ALLOC, RC_ALLOC, FREE |
| Concurrency | MAKE_CLOSURE, FUNC_REF, SPAWN, PARALLEL_FOR, AWAIT |
| SSA | PHI |

### LIR Tools

- **Printer** (`print.c`): LLVM-style text format: `%0 = add %1, %2 : Int`. Named blocks (`entry`, `if.then`, `while.body`).
- **Verifier** (`verify.c`): Validates every block has a terminator, all branch targets are valid, all value references exist, no use-before-def. Collects all errors.

---

## Unreachable functions

**Files:** `src/lir/lir_reach.h`, `src/lir/lir_reach.c`

Before optimization, `iron_lir_prune_unreachable` removes every function the
program cannot call (#1123): the prelude and imported modules (`ml` declares
thousands of operators) were otherwise optimized, emitted with external
linkage and compiled by clang. Roots are `main`, the test functions,
lifted functions (closures, task and parallel-for bodies, module init and
deinit), the hooks the emitter calls by name (`drop`, `copy`, `hash`,
`equals`, `to_string`, and any method named like an interface method, for
the dispatchers), and in a library archive every function that is not the
standard library's. Edges are the function names instructions carry (direct
calls, FUNC_REF, MAKE_CLOSURE, SPAWN, PARALLEL_FOR), compared
case-insensitively without the `Iron_` prefix, so a mismatch keeps a
function rather than dropping one. Extern functions and runtime stubs are
pruned like the rest.

A function or method declared in a library's `.iron-stub` is not a runtime
stub. It is an Iron function defined in the library's archive
(`is_library_decl`): it is lowered with the signature of a function that has
a body (a receiver by pointer unless the method is `readonly`, lent
parameters, `var` parameters, the hidden result of a `readonly` function
that returns a fixed array), it is extern, and C emission writes its
prototype with the function that writes the library's own
(`emit_func_signature`). `tests/integration/stub_abi.sh` compares the two.
A private function or method is declared the same way when the source of a
generic function or object in the stub names it (`StubPrivate` and
`StubMethod`, `printer.c`): the consumer instantiates that source and calls
the archive's function, which a library build always keeps and emits with
external linkage. `tests/integration/stub_private_funcs.sh` runs each shape
against the same program built from the library's source.
The copies `iface_defaults.c` makes of an interface's default methods are
functions of the archive too, so the stub declares them in their object, as it
does the methods a patch gives an implementor (`stub_emit_object`, #2886): the
consumer's own pass finds the method there and makes no second copy. It makes
them for the instances of a generic object, which are its own.
`tests/integration/stub_iface_defaults.sh` runs them.

A free function of an archive has the same name in both builds
(`plan_user_func_names`, `hir_lower.c`). Its HIR name starts with `@lib`,
which no source name can do, and its C name with `Iron__iron_lib`.
A private function also carries the package word from the stub's
initialization and its length. The methods in either build cannot change
these names, and two libraries can each define a private helper of the
same name. An `extern func` keeps its C name.

The two builds also each emit the types that cross between them. For an
interface that means its tag enum, its union and its split list
(`Iron_SplitList_<Iface>`), all of which a whole-program build shapes from
what the program does: implementors nothing constructs are left out, a list
stores only the fields that are read, or one array per field, or drops its
order index. None of that may differ between a library and its consumer, so
`iron_iface_fix_library_abi` (`iface_collect.c`, called by the build after
analysis) keeps every implementor alive in a library build, and in a
consumer every implementor a stub declares, and marks the interfaces
concerned (`library_abi`: all of them in a library, those a stub declares
in a consumer). `emit_split.c` gives the list of a marked interface the
layout that follows from the declarations: one array of whole objects per
implementor in tag order, then the order index. The stub declares the
private implementors of the interfaces it declares for the same reason
(`stub_private_take_implementors`, `printer.c`).
`tests/integration/stub_iface_list.sh` compares the three types between
the library's C and the consumer's. An object of the consumer that
implements a library's interface could not be known to the archive, so it
is refused (`E0339`, `report_library_interface` in `typecheck.c`, #1625).
An instance the consumer makes of a generic object of the library loses the
library's interfaces when it is made (`drop_library_interfaces` in
`generics.c`), so it is in no union and has no tag.

A library stub normally carries only the template. A concrete instance
the library made can still be needed for an interface's set of tags or
for the type of an inferred global. The printer follows those references
as it does for private types and marks a retained declaration with
`//iron:instance`. Only a stub can set this marker. When the consumer
asks for that instance, `materialize_one` reuses the declaration in the
same stub. Other instances are built in the consumer. Their functions
and methods have internal linkage there, even when the archive also
instantiated them (#1694).

The same holds for what a value of a library type runs without a call
being written (#1611). The stub of an object declares, with empty bodies,
every `init` (one without `pub` too, which a consumer may not call:
`E0320`) and the `drop` and `copy` blocks. `Name(args)` in a consumer calls
the archive's `Iron_name_init` (the body is empty in the stub, so the
field-wise construction that an object without an `init` gets would
otherwise be chosen), and the consumer's own drop and copy glue for the
type, and for every type that holds one, calls the archive's
`Iron_name_drop` and `Iron_name_copy`. A consumer never builds the body of
a block of a library type. `tests/integration/stub_blocks.sh` runs each
shape against the same program built with the library's source.

A hook of a declared type is a root only once a live function uses the type
(#1287): the pass alternates between the function closure and the types the
live functions use until neither grows. A name that only ends like a hook
(`Ml.as_strided_copy`, key `ml_as_strided_copy`, where `Ml` is a declared
type) is not one; a hook with no declared type before it (a builtin's) is
always kept.

After optimization, `iron_lir_prune_unused_types` removes the type
declarations nothing left uses: a type is used when a function signature,
an instruction, a global or an extern declaration names it, directly or
through a field, a payload, an element, a parameter or an interface
implementor of a type in use. The emitter then writes no struct, enum or
helper for the others, and numbers type tags (`IRON_TAG_T`) and string
literals over what remains. Block labels are numbered per function, so the
C of a function does not depend on the functions before it. `c_names.c`
stays the one place that spells a type's C name.

---

## Stage 7: LIR Optimization

**Directory:** `src/lir/`
**Files:** `lir_optimize.h`, `lir_optimize.c`
**Input:** `IronLIR_Module`
**Output:** Optimized `IronLIR_Module` + `IronLIR_OptimizeInfo` (metadata for emission)

Six optimization passes run in a fixpoint loop (iterate until no changes, max 32 iterations). The verifier runs between every pass to catch bugs at the exact pass that introduced them.

### Optimization Pipeline

```
phi_eliminate  ->  array_param_modes  ->  array_repr_optimize
       |
       v
  Fixpoint Loop:
    copy_propagation  ->  constant_folding  ->  DCE
         ->  store_load_elimination  ->  strength_reduction
       |
       v
  compute_use_counts  ->  compute_func_purity  ->  compute_inline_eligible
```

**Pre-optimization passes (run once):**
1. **Phi elimination**: Converts SSA phi nodes to alloca+store+load pattern for C emission
2. **Array parameter mode analysis**: Determines if array parameters can use pointer+length instead of Iron_List_T. Iterative convergence across the call graph. Not run for a library archive: its callers are compiled later from the stub, so every function keeps the signature its declaration gives it.
3. **Array representation optimization**: Marks small arrays (<=256 elements) as stack-eligible. Escape analysis revokes stack eligibility if the array escapes.

**Fixpoint passes (iterate until stable):**
4. **Copy propagation**: Eliminates trivial LOAD copies by replacing all uses with the original value. Targets the alloca-with-single-store pattern from phi elimination.
5. **Constant folding**: Evaluates compile-time constant arithmetic (CONST_INT op CONST_INT) in place. Handles addition, subtraction, multiplication, division, modulo, and all comparisons.
6. **Dead code elimination**: Worklist-based liveness analysis. Seeds from side-effecting instructions (CALL, STORE, RETURN, SET_INDEX, etc.), propagates through operand chains, removes non-live pure instructions.
7. **Store/Load elimination**: Forward dataflow scan per basic block. Tracks last-stored value per alloca. Non-escaped allocas survive CALL instructions (escape analysis via address-taken tracking). SET_INDEX/SET_FIELD invalidate tracked entries.
8. **Strength reduction**: Detects affine `a*i + b` patterns in loop bodies (where `i` is an induction variable and `a`, `b` are loop-invariant). Replaces multiply with an induction variable that increments by `a` each iteration. Uses dominator tree and natural loop analysis infrastructure (nested loop tree with parent references).

**Local shared objects (#2034).** After matching retains with releases,
`rc_local_cells` in `src/lir/lir_optimize.c` examines the remaining uses
of each fresh shared allocation. When only its scalar fields are read,
the reads can use the original construction. The pass removes the cell
and its count operations together. The proof and its limits are in
[RC-ELISION.md](dev/RC-ELISION.md).

**Verified check elision (`elide_checks.c`, #1133):** before the analyses below, a release build with `elide_checks` on removes the generation checks and loop, receiver and interface pins of functions the borrow checker found fully verified (`Iron_BorrowFunc.elidable`, matched through `IronLIR_Func.source_decl`), for checks whose rules are all eligible in `src/analyzer/borrow_elide.c`. No rule is, so the pass removes nothing in a real build; `ironc_elide_measure` with `IRON_ELIDE_FORCE` exercises it for the differential oracle and the benchmarks. See `docs/dev/BORROW-CHECK.md`, "Dropping run-time checks".

**Integer overflow checks (`overflow_ranges.c`, #3613):** in a build with `--check-overflow` the lowering marks the integer operators written in the source (`overflow_checked`; compiler-added arithmetic and `wrapping_add` and its like are not marked), and the emitter writes them as the `iron_ck_*` helpers of `iron_runtime.h`. A marked instruction can stop the program, so no pass drops it, moves it or merges it with one of another round. After inlining, `iron_lir_overflow_ranges` computes the values each integer can hold, takes the mark off an operator whose result always fits, and notes the loop counters that are never negative, which the emitter states to the C compiler so that it can prove more. `iron_lir_conditions_as_branches` keeps each side of `a or b` a branch of its own for the same reason. In any other build nothing is marked and both passes do nothing.

**Post-optimization analysis (for C emission):**
9. **Use-count analysis**: Counts references to each ValueId. Used by expression inlining.
10. **Function purity analysis**: Transitively determines which functions are pure (no side effects). Enables call inlining in expressions.
11. **Inline eligibility**: Marks single-use pure values as inlineable at their use site during C emission.

### Supporting Infrastructure

- **Dominator tree**: Iterative Cooper-Harvey-Kennedy algorithm. Computed per function, recomputed each fixpoint iteration.
- **Natural loop analysis**: `IronLIR_LoopInfo` structs with header, latch, preheader, body blocks, induction variable, and parent (for nested loops).
- **Purity classification**: `iron_lir_instr_is_pure()` classifies all 37 instruction kinds. Pure instructions can be eliminated by DCE and inlined during emission.
- **CLI flags**: `--dump-ir-passes` prints IR after each pass. `--no-optimize` skips all optimization passes (for A/B benchmark comparison).

---

## Stage 8: C Emission

**Directory:** `src/lir/`
**Files:** `emit_c.h`, `emit_c.c`
**Input:** Optimized `IronLIR_Module` + `IronLIR_OptimizeInfo`
**Output:** C source string (arena-allocated)

Emits valid C11 code from the optimized LIR. This is a pure rendering pass with no transformations.

### Emission Phases

1. Include directives (runtime, stdint, stdlib, string, stdio, math, stdlib modules)
2. Forward declarations (`typedef struct Iron_Foo Iron_Foo;`)
3. Struct bodies and interface unions, each after what it holds inline. A type reached through a list, a table or a lock only needs a name, and what takes it by size (the functions of a table, an optional of it) is written once its struct is
4. Enum definitions with explicit values
5. Function prototypes
6. Lifted function bodies (lambdas, spawn bodies, parallel-for chunk functions)
7. Function implementations
8. `main()` wrapper calling `iron_runtime_init()`, `Iron_main()`, `iron_runtime_shutdown()`

### Expression Inlining

During emission, single-use pure values are inlined at their use site via `emit_expr_to_buf()`. Instead of:
```c
int64_t _v10 = _v2;
int64_t _v13 = _v11 * _v12;
int64_t _v14 = _v10 + _v13;
```
The emitter produces:
```c
int64_t _v14 = (_v2 + (_v11 * _v12));
```

Inlining rules:
- Only single-use pure values are inlined
- No inlining across basic block boundaries
- Calls to pure functions (including known-pure builtins) can be inlined
- No value is moved past an instruction that writes memory, and a value that can stop the program (a checked index, an integer division, modulo or shift, a call, a generation check, counting the operands folded into it) is not moved past another one that can: which check fires first is observable (manual 7.5.1, #1162). `tests/integration/ordering/run_ordering.sh` builds the ordering fixtures at every optimization level and with forced check elision and compares their output, runs the happens-before litmus tests (also under TSan in the `tsan` workflow), and reads the generated C of `calls_order.iron` to check that no call with a capability or synchronizing operation changes order
- Always parenthesized for correctness
- Long expressions break at ~120 characters
- Clarifying comments added for casts, constructs, and deep expressions

### Type Mapping

| Iron Type | C Type |
|-----------|--------|
| Int | int64_t |
| Float | double |
| Bool | bool |
| String | Iron_String |
| Object | Iron_<Name> (struct) |
| Nullable | Iron_Optional_<Type> |
| RC | <Type>* |
| Array | Iron_List_<Type> or stack array (int64_t*) |
| Function | void* |

---

## Stage 9: C Compilation

The emitted C is written to a temporary file and compiled by clang (preferred) or gcc:

```
clang -std=c11 -Wall -Werror -O3 \
  -I<lib>/runtime -I<lib>/stdlib \
  -o <binary> <generated.c> \
  -L<lib>/runtime -liron_runtime -lpthread -lm
```

The temporary C file is deleted after compilation unless `--debug-build` is specified.

On Linux and macOS each C source of a native build (the generated program,
the runtime and the standard library modules it uses) goes through the C
object cache in `src/cli/cc_cache.c`: it is compiled on its own with the
same flags plus `-MD`, the object is stored under `~/.iron/cache/c/`
(`$IRON_CACHE_DIR/c/`), and the final clang command links the objects.
The key covers the pinned clang, the host, every flag, the environment
variables clang reads and the content of each file the compilation read
(from the `-MD` output), so a lookup re-hashes those files and an edit to
any of them is a miss. Entries are renamed into place and runtime misses
are compiled under a per-directory `flock`, so parallel builds share one
compilation. A `--debug` build compiles the program in the link command
(the clang driver then writes the dSYM on macOS); only its runtime
objects are cached. Without the cache (`--no-c-cache`, `IRON_NO_C_CACHE=1`,
an unwritable cache directory, or a failed compilation) the single clang
command compiles every source as before.

A default build (also with `--dev`) of a program with 2,000 functions or
more cuts the generated C into units first (`src/cli/c_units.c`), each an
entry of the object cache: they compile in parallel, and an edit inside one
function compiles one of them. A source file with 1,000 functions is a unit
of its own and the others are grouped by a hash of their path. The cut reads
the finished C text as top-level items. A unit has its own functions and
what they reach: prototypes, types, static helpers and literals are
repeated, while module globals are defined in unit 0 and declared hidden
elsewhere. What the cut cannot read, or units that do not compile or link,
make the program one file as before. `--release`, `--debug` and
`--debug-build` builds are always one file. `IRON_C_UNITS=force` cuts every
default build by function and makes a cut that fails an error, which is how
the corpus tests it (`tests/integration/c_units`); `IRON_C_UNITS=off` cuts
none.

Above it, `src/cli/result_cache.c` keeps the result of a whole `check`,
`build` or `test` of a package. Its key and the argument for why a kept
result cannot be stale are in `src/cli/result_cache.h`. It rests on
`src/util/io_record.h`: a source of the compiler that reads a file, asks the
file system or starts a program includes that header last, so the call is
recorded (`test_command_cache_sources` fails otherwise), and a new flag of
`ironc` is not cached until it is added to the list in `result_cache.c`.

---

## Runtime Library

**Directory:** `src/runtime/`
**Files:** `iron_runtime.h`, `iron_string.c`, `iron_collections.c`, `iron_rc.c`, `iron_builtins.c`, `iron_threads.c`

Separate CMake target (`iron_runtime`) linked into every Iron binary. Provides:
- **Strings**: `Iron_String` with reference-counted backing, concatenation, substring, interpolation helpers
- **Collections**: `Iron_List_T` generic dynamic arrays, `Iron_Map`, `Iron_Set`
- **Reference counting**: `Iron_Rc` with increment/decrement/free
- **Builtins**: `println`, `print`, `range`, `len`, `abs`, `min`, `max`, type conversion functions
- **Threading**: Thread pool for `parallel for`, spawn/await via pthreads

---

## Standard Library

**Directory:** `src/stdlib/`
**Modules:** `math` (`iron_math.c`), `io` (`iron_io.c`), `time` (`iron_time.c`), `log` (`iron_log.c`)

Each module has a C implementation (linked with the runtime) and an optional `.iron` wrapper file for high-level APIs. Imported via `import math`, `import io`, etc.

---

## Diagnostics

**Directory:** `src/diagnostics/`
**Files:** `diagnostics.h`, `diagnostics.c`

Rust-style error reporting with source snippets, line/column arrows, and suggestions. `Iron_DiagList` collects diagnostics from all pipeline stages. `Iron_Span` on every AST/HIR/LIR node enables precise error locations.

Error codes are namespaced: `IRON_ERR_LEX_*` (100s), `IRON_ERR_PARSE_*` (200s), `IRON_ERR_SEM_*` (300s), `IRON_ERR_LIR_*` (400s), `IRON_ERR_HIR_*` (500s).

---

## CLI Toolchain

**Directory:** `src/cli/` (ironc), `src/project/` (iron)

Two binaries:
- **`ironc`** — Raw compiler. `ironc build`, `ironc run`, `ironc check`, `ironc fmt`, `ironc test`.
- **`iron`** — Project tool. `iron init`, `iron build`, `iron run`, `iron check`, `iron test`. Discovers `ironc` as a sibling binary. Manages `iron.toml` projects.

Iron has no package manager: there is no registry, no fetching, and no lockfile. Third-party Iron code is vendored as source under a project's `vendor/` directory; `iron build` concatenates everything under `vendor/` and the project's `src/*.iron` into `target/combined.iron` and compiles that as one unit. A vendored directory that has its own `iron.toml` and `src/` contributes only `src/`; `tests/`, `examples/`, `target/`, and hidden directories are skipped.

---

## Memory Management

The compiler uses arena allocation throughout:
- **AST arena**: Allocated during parsing, freed after compilation
- **HIR arena**: Internal to `IronHIR_Module`, freed after HIR-to-LIR lowering
- **LIR arena**: Allocated for LIR construction, freed after C emission
- **stb_ds**: Used for dynamic arrays (`arrput`/`arrlen`) and hash maps (`hmput`/`hmget`) across all stages

Each pipeline stage owns its arena. Stages do not share arenas, preventing use-after-free across stage boundaries.

---

## File Size Summary

| Component | Lines |
|-----------|-------|
| HIR (src/hir/) | ~5,700 |
| LIR (src/lir/) | ~8,100 |
| Frontend (lexer + parser + analyzer + comptime + diagnostics) | ~9,800 |
| Runtime + Stdlib | ~2,000 |
| CLI (ironc + iron) | ~3,500 |
| **Total compiler** | **~29,100** |
