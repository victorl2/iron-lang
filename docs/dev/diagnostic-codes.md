# Iron diagnostic code registry

This is the complete registry for diagnostics produced by the compiler and
language server. The definitions in `src/diagnostics/diagnostics.h` are the
source of truth for allocation. `scripts/check_diagnostic_docs.py` requires
each definition to have exactly one row here, rejects duplicate numbers, and
rejects documentation references to unknown codes.

`emitted` means a current compiler path can produce the code. `reserved`
keeps a number allocated for an internal check that is not currently reached.
`retired` keeps compatibility with an older diagnostic and must not be reused.
Each code also has an entry for the person or tool that meets it,
`docs/diagnostics/<CODE>.md`: what it means, a minimal program that gets it,
and the fix. The same script holds that every code has one; the doc tests
compile the programs.
The example column gives a minimal trigger or, for compiler-bug diagnostics,
the invalid internal state being reported.

| Code | Source symbol | Meaning | Example | Status |
|---|---|---|---|---|
| E0001 | `IRON_ERR_UNTERMINATED_STRING` | String literal has no closing quote. | `val s = "open` | emitted |
| E0002 | `IRON_ERR_INVALID_CHAR` | Source contains an invalid character or a C-style logical operator. | `true && false` | emitted |
| E0003 | `IRON_ERR_INVALID_NUMBER` | Numeric literal has invalid digits or a suffix. | `0xGG` | emitted |
| E0004 | `IRON_ERR_LEXER_OOM` | Lexer could not allocate memory. | Lexing when the arena allocator fails. | emitted |
| E0005 | `IRON_ERR_STRING_TOO_LONG` | One string literal exceeds the lexer limit. | A string literal longer than 4095 bytes. | emitted |
| E0101 | `IRON_ERR_UNEXPECTED_TOKEN` | Token is not valid in its grammar position. | `}` at top level. | emitted |
| E0102 | `IRON_ERR_EXPECTED_EXPR` | Parser expected an expression. | `val x =` | emitted |
| E0103 | `IRON_ERR_EXPECTED_RBRACE` | Block is missing `}`. | `func main() {` | emitted |
| E0104 | `IRON_ERR_EXPECTED_RPAREN` | Parenthesized form is missing `)`. | `println("x"` | emitted |
| E0105 | `IRON_ERR_EXPECTED_COLON` | A required colon is missing. | `val x Int = 1` | emitted |
| E0106 | `IRON_ERR_EXPECTED_ARROW` | A match arm is missing `->`. | `match x { A 1 }` | emitted |
| E0107 | `IRON_ERR_PARSE_DEPTH_EXCEEDED` | Syntax nesting exceeds the parser recursion limit. | Thousands of nested parentheses. | emitted |
| E0175 | `IRON_ERR_KEYWORD_NOT_BINDING_NAME` | Reserved keyword used as a binding name. | `val copy = 1` | emitted |
| E0176 | `IRON_ERR_MISSING_VAL_VAR` | Binding or field omits `val` or `var`. | `count: Int = 0` in an object. | emitted |
| E0177 | `IRON_ERR_FUNC_TYPE_RETURN` | A function type must state its return type. | Use `f: func()` where `f: func() -> Void` is required. | emitted |
| E0200 | `IRON_ERR_UNDEFINED_VAR` | Identifier has no declaration in scope. | `println(missing)` | emitted |
| E0201 | `IRON_ERR_DUPLICATE_DECL` | Name is declared more than once in the package namespace. | Two files both declare `func run() {}`. | emitted |
| E0202 | `IRON_ERR_TYPE_MISMATCH` | Expression does not have the required type; also a name that is no interface in an `impl` list or as the bound of a type parameter (#1536). | `val n: Int = "x"` | emitted |
| E0203 | `IRON_ERR_VAL_REASSIGN` | Immutable binding is reassigned. | `val n = 1` followed by `n = 2`. | emitted |
| E0204 | `IRON_ERR_NULLABLE_ACCESS` | Nullable value is used without narrowing. | Read `p.x` where `p: Point?`. | emitted |
| E0205 | `IRON_ERR_MISSING_IFACE_METHOD` | Interface implementation omits a required method. | `object P impl Printable` without `to_string`. | emitted |
| E0206 | `IRON_ERR_GENERIC_CONSTRAINT` | Type argument does not satisfy its constraint: an object that does not declare `impl` for the interface (the help says to add it), or an interface type, for which it names the member that keeps it from covering the constraint; for `Hashable`, any interface type other than `Hashable` itself and any `shared` type. | Use a non-Hashable object as a map key. | emitted |
| E0207 | `IRON_ERR_ESCAPE_NO_FREE` | Heap allocation escapes without explicit ownership action. | Return `heap P()` without `leak`. | emitted |
| E0208 | `IRON_ERR_PARALLEL_MUTATION` | Parallel loop mutates an outer binding. | Increment an outer `var` in `for ... parallel`. | emitted |
| E0209 | `IRON_ERR_IMPORT_NOT_FOUND` | Imported module or package path does not exist. | `import missing_module` | emitted |
| E0210 | `IRON_ERR_SELF_OUTSIDE_METHOD` | `self` is used outside a method. | `func f() { println(self) }` | emitted |
| E0211 | `IRON_ERR_SUPER_NO_PARENT` | `super` is used where there is no parent object. | Use `super.f()` in a base object. | reserved |
| E0212 | `IRON_ERR_FREE_NON_HEAP` | `free` targets a value not allocated with `heap`, or a `val` allocated in an arena with `heap(in: a)`, which is never freed individually. | `val p = P()` then `free p`. | emitted |
| E0213 | `IRON_ERR_LEAK_NON_HEAP` | `leak` targets a non-heap value. | `val p = P()` then `leak p`. | emitted |
| E0214 | `IRON_ERR_LEAK_RC` | `leak` targets a `shared` value. | `val p = shared P()` then `leak p`. | emitted |
| E0215 | `IRON_ERR_RETURN_TYPE` | Return expression has the wrong type. | Return `"x"` from `func f() -> Int`. | emitted |
| E0216 | `IRON_ERR_ARG_COUNT` | Call has the wrong number of arguments. | Call `f()` when `f` requires one argument. | emitted |
| E0217 | `IRON_ERR_ARG_TYPE` | Call argument has the wrong type. | Pass `String` to an `Int` parameter. | emitted |
| E0218 | `IRON_ERR_NOT_CALLABLE` | Expression cannot be called. | `val n = 1` then `n()`. | emitted |
| E0219 | `IRON_ERR_NO_SUCH_FIELD` | Type has no requested field. | Read `p.missing`. | emitted |
| E0220 | `IRON_ERR_NO_SUCH_METHOD` | Type has no requested method. Also `find` on a map that has no answer to give: one that lends its values, or whose value type is already optional. | Call `p.missing()`, or index a collection through a pointer; `m.find(k)` with `m: Map[String, Int?]`. | emitted |
| E0221 | `IRON_ERR_PRIVATE_ACCESS` | Legacy private-access diagnostic. | No current trigger; cross-file access uses E0320. | retired |
| E0222 | `IRON_ERR_NUMERIC_CONVERSION` | Numeric kinds cannot be mixed implicitly. | Add an `Int` and a `Float`. | emitted |
| E0223 | `IRON_ERR_CIRCULAR_TYPE` | By-value type recursively contains itself: through fields, `T?`, tuples, fixed arrays, enum payloads (other than the enum itself) or an interface's implementors. The message names the cycle. | `object Node { val next: Node }`, `object B impl I { val inner: I }` | emitted |
| E0224 | `IRON_ERR_NONEXHAUSTIVE_MATCH` | Match does not cover every variant. | Match one case of a two-case enum without `else`. | emitted |
| E0225 | `IRON_ERR_PATTERN_ARITY` | Pattern payload count differs from the variant. | Match `Some(a, b)` when `Some` has one payload. | emitted |
| E0226 | `IRON_ERR_UNREACHABLE_ARM` | Earlier match arm already covers this arm. | Put a variant arm after `else`. | emitted |
| E0227 | `IRON_ERR_BINDING_SHADOWS` | Pattern binding would shadow an existing name. | Bind `x` in a pattern when `x` is already in scope. | emitted |
| E0228 | `IRON_ERR_UNKNOWN_VARIANT` | Enum variant name does not exist. | Construct `Color.Purple` when it is undeclared. | emitted |
| E0229 | `IRON_ERR_EMPTY_LITERAL_NO_TYPE` | Empty list has no element type from context, or an unannotated binding or a `match` subject would take a type with an undecided part (`null`, `weak null`, a generic variant without payload, `Box.null()`). | `val xs = []`, `val (a, b) = (Mb.No, 1)`, `match Mb.No { ... }` | emitted |
| E0230 | `IRON_ERR_COMPTIME_STEP_LIMIT` | Compile-time evaluation exceeds its step budget. | An unbounded comptime loop. | emitted |
| E0231 | `IRON_ERR_COMPTIME_RESTRICTION` | Construct is unavailable during comptime evaluation. | Call `.push()` in a comptime function. | emitted |
| E0232 | `IRON_ERR_COMPTIME_ERROR` | Compile-time evaluation failed. | Divide by zero in a comptime expression. | emitted |
| E0233 | `IRON_ERR_BITWISE_NON_INT` | Bitwise operator receives a non-integer. | `true & false` | emitted |
| E0234 | `IRON_ERR_MUT_FIELD_IMMUT_RECV` | Field write uses an immutable receiver. | Assign `p.x` where `p` is `val`. | emitted |
| E0235 | `IRON_ERR_MUT_CALL_ON_VAL` | Mutating method is called on an immutable value. | Call `p.move()` where `p` is `val`. | emitted |
| E0236 | `IRON_ERR_MUT_ON_PRIMITIVE` | `mut` receiver form is invalid for a primitive. | Declare a mutating receiver on `Int`. | reserved |
| E0237 | `IRON_ERR_ACCESSOR_NAME_RESERVED` | Method collides with a generated accessor or destructor name. | Declare `drop` as an ordinary method. | emitted |
| E0238 | `IRON_ERR_READONLY_WRITE_SELF` | Readonly method writes `self`. | Assign `self.x` in a `readonly func`. | emitted |
| E0239 | `IRON_ERR_READONLY_CALLS_MUTATING` | Readonly method calls a mutating method. | Call `self.reset()` from a readonly method. | emitted |
| E0240 | `IRON_ERR_PURE_IO` | Pure method performs I/O. | Call `println` in a `pure func`. | emitted |
| E0241 | `IRON_ERR_PURE_MUTABLE_GLOBAL` | Pure method reads mutable global state. | Read a top-level `var` in a pure method. | emitted |
| E0242 | `IRON_ERR_PURE_NON_PURE_CALL` | Pure method calls a non-pure function. | Call an ordinary method from a pure method. | emitted |
| E0243 | `IRON_ERR_PURE_PARAM_WRITE` | Pure method writes a parameter. | Assign a `var` parameter in a pure method, or a field or an element of it; change it with a method; give it to another `var` parameter. | emitted |
| E0244 | `IRON_ERR_PURE_WRITE_SELF` | Pure method writes `self`. | Assign `self.x` in a pure method. | emitted |
| E0245 | `IRON_ERR_TIER_MODIFIER_PLACEMENT` | `static`, `readonly` or `pure` is misplaced or combined illegally. | Write `readonly func` at top level. | emitted |
| E0246 | `IRON_ERR_INIT_READ_BEFORE_ASSIGN` | `init` reads a field before assigning it. | Read `self.x` before its initialization. | emitted |
| E0247 | `IRON_ERR_INIT_UNASSIGNED_EXIT` | `init` can exit with an unassigned field. | Omit assignment to a required field. | emitted |
| E0248 | `IRON_ERR_INIT_VAL_DOUBLE_ASSIGN` | `init` assigns a `val` field twice. | Set `self.id` on two paths that both run. | emitted |
| E0249 | `IRON_ERR_INIT_METHOD_ON_PARTIAL` | Partially initialized `self` is used as a whole, or a lambda, a task or a parallel loop stores a field the `init` has not assigned. | Call `self.check()` or `register(self)` before all fields are assigned. | emitted |
| E0250 | `IRON_ERR_INIT_EARLY_RETURN` | `init` returns before initialization completes. | `return` before assigning all fields. | emitted |
| E0251 | `IRON_ERR_INIT_DELEGATION` | Initializer delegation form is invalid. | Delegate after assigning a field. | emitted |
| E0252 | `IRON_ERR_INIT_RETURN_VALUE` | Initializer returns a value. | `return 1` in `init`. | emitted |
| E0253 | `IRON_ERR_PATCH_ADDS_FIELD` | Patch attempts to add storage. | Put `var x: Int` in `patch object P`. | emitted |
| E0254 | `IRON_ERR_PATCH_TARGET_NOT_FOUND` | Patch names no object. | `patch object Missing {}` | emitted |
| E0255 | `IRON_ERR_PATCH_CONFLICT` | Patch redeclares an existing member. | Two patches define the same method. | emitted |
| E0256 | `IRON_ERR_IFACE_CANNOT_DECLARE_INIT` | Interface declares an initializer. | Put `init()` in an interface. | emitted |
| E0257 | `IRON_ERR_IFACE_METHOD_TIER_MISMATCH` | Implementor weakens an interface method tier. | Ordinary implementation of a pure interface method. | emitted |
| E0258 | `IRON_ERR_IFACE_CONFORMANCE_MISSING` | Superseded conformance diagnostic. | No current trigger; missing methods use E0205. | retired |
| E0259 | `IRON_ERR_SELF_OUTSIDE_CONTEXT` | `Self` is used outside an object or interface context. | Return `Self` from a top-level function. | emitted |
| E0260 | `IRON_ERR_V3_RECEIVER_SYNTAX` | Removed v3 receiver syntax was used. | Use the old standalone receiver form. | emitted |
| E0261 | `IRON_ERR_V3_MUT_RECEIVER` | Removed `mut` receiver spelling was used. | Write an old `mut self` declaration. | emitted |
| E0262 | `IRON_ERR_V3_INLINE_DEFAULT` | Object field has a removed inline default. | `var x: Int = 0` inside an object. | emitted |
| E0263 | `IRON_ERR_V3_MUT_KEYWORD` | Removed `mut` binding keyword was used. | `mut x = 1` | emitted |
| E0264 | `IRON_ERR_V3_NO_INIT` | Object requiring initialization has no `init`. | Declare fields but no initializer. | emitted |
| E0265 | `IRON_ERR_VAL_FIELD_REASSIGN` | Immutable field is assigned after initialization. | Assign a `val` field in an ordinary method. | emitted |
| E0266 | `IRON_ERR_PARM_READ_ONLY` | Read-only parameter is mutated. | Assign an ordinary parameter in the callee. | emitted |
| E0267 | `IRON_ERR_PARM_VAR_SLOT_NEEDS_MUT` | `var` parameter receives a read-only place. | Pass a `val` binding to a `var` parameter. | emitted |
| E0268 | `IRON_ERR_PTR_NO_ARITH` | Checked pointer arithmetic is forbidden. | Add one to `*Int`. | emitted |
| E0269 | `IRON_ERR_PTR_CAST_SIZE_MISMATCH` | Pointer cast changes pointee size. | Former checked pointer size check. | retired |
| E0270 | `IRON_ERR_PTR_ADDRESS_OF_TEMPORARY` | Address is taken from a temporary. | `sink(make())` for a checked pointer parameter | emitted |
| E0271 | `IRON_ERR_PTR_ESCAPE_STACK_REF` | Pointer to a stack local escapes its frame, or a closure or a task that may outlive the call captures `self` or a `var` parameter. | Return `local` from a function returning a checked pointer; `return func() -> Int { return self.n }` in a method. | emitted |
| E0272 | `IRON_ERR_PTR_NULL_DEREF` | Null is assigned to a non-null pointer or dereferenced. | `val p: *Int = null` | emitted |
| E0273 | `IRON_ERR_HEAP_BAD_POSITION` | `heap` appears outside an allocation expression. | `val p: heap P = heap P()` | emitted |
| E0274 | `IRON_ERR_FREE_NOT_BINDING` | `free` target is not a binding name. | `free holder.item` | emitted |
| E0275 | `IRON_ERR_LEAK_NOT_BINDING` | `leak` target is not a binding name. | `leak holder.item` | emitted |
| E0276 | `IRON_ERR_DEFER_FORM_UNSUPPORTED` | Old restriction on general `defer`. | No current trigger; general defer is implemented. | retired |
| E0277 | `IRON_ERR_READONLY_PARAM_MUTATION` | Readonly method assigns a parameter. | Assign a parameter inside a readonly method. | emitted |
| E0278 | `IRON_ERR_READONLY_IO` | Readonly method performs I/O. | Call `println` inside a readonly method. | emitted |
| E0279 | `IRON_ERR_READONLY_HEAP_ESCAPE` | Readonly method allocates owning storage. | Use `heap P()` or `shared P()` in a readonly method. | emitted |
| E0280 | `IRON_ERR_READONLY_RETURN_TYPE` | Readonly method returns a non-readonly-compatible type. | Return an owning list from a readonly method. | emitted |
| E0281 | `IRON_ERR_READONLY_IFACE_CONFORMANCE` | Interface readonly method has a mutating implementation. | Implement readonly interface method as ordinary. | emitted |
| E0282 | `IRON_ERR_VEC_STRICT_LENGTH_MISMATCH` | Fixed array literal has the wrong length. | Assign two elements to `[Int; 3]`. | emitted |
| E0283 | `IRON_ERR_VEC_BOUNDED_TO_FIXED_FORBIDDEN` | Fixed and bounded arrays require explicit conversion. | Assign `[Int; <=3]` to `[Int; 3]`. | emitted |
| E0284 | `IRON_ERR_DROP_DUPLICATE` | Object declares more than one `drop`. | Two `drop` blocks in one object. | emitted |
| E0285 | `IRON_ERR_COPY_DUPLICATE` | Object declares more than one `copy`. | Two `copy` blocks in one object. | emitted |
| E0286 | `IRON_ERR_COPY_OF_NOCOPY_TYPE` | An operation would copy a single-owner value or consume a value lent by the caller, including reading one out of a list or table by copy (binding `m.get(k)`, `values()`, `get_or`, `copy()`, destructuring a tuple binding). The diagnostic identifies the source, operation and nocopy type. | Store a closure that captures a nocopy handle. | emitted |
| E0349 | `IRON_ERR_MATCH_ARM_NOT_CONSTANT` | An integer arm of an integer match subject is not an integer literal or a constant expression with a value: the arm could never match (#1602). | `match n { m -> { } else -> { } }` with `val m = 3`; `match n { 1 / 0 -> { } else -> { } }` | emitted |
| E0840 | `IRON_ERR_THREADSAFE` | A written thread-safety promise fails. The diagnostic identifies the first unsafe field, capture, or type argument. | Store a closure capturing a mutable local in a `threadsafe func() -> Void` field. | emitted |
| E0841 | `IRON_ERR_FOREIGN_FUNC_NOT_THREADSAFE` | A parameter of an `extern func` hands foreign code a function whose type is not `threadsafe`, or an interface value whose interface is not `threadsafe` and that is not in a field written `threadsafe`: written in the parameter, or in a field or an enum payload of what the parameter hands over (the diagnostic names the field or the variant). Foreign code may call the function, or one the object behind the interface value holds, from any thread, so its captures must be checked. | `extern func register(cb: func(Int) -> Void)` | emitted |
| E0287 | `IRON_ERR_DROP_NOT_READONLY` | `drop` carries the forbidden readonly modifier. | `readonly drop {}` | emitted |
| E0288 | `IRON_ERR_DROP_NO_EARLY_RETURN` | `drop` returns before cleanup finishes. | `return` inside `drop`. | emitted |
| E0289 | `IRON_ERR_PTR_REGIME_MISMATCH` | Checked and unchecked pointer regimes are mixed. | Assign `*T` to `*unchecked T`. | emitted |
| E0290 | `IRON_ERR_CANCELLED` | Analysis was cancelled by the language-server client. | Cancel an in-flight analysis request. | emitted |
| E0291 | `IRON_ERR_COMPTIME_FS_DISABLED_IN_LSP_MODE` | LSP analysis refuses compile-time filesystem access. | Call `read_file` during editor analysis. | emitted |
| E0292 | `IRON_ERR_TYPE_MISMATCH_LITERAL` | Literal cannot be adapted to the required type. | Assign `300` to `Int8`. | emitted |
| E0293 | `IRON_ERR_MISSING_RETURN` | Value-returning function, or spawn body that returns a value, has a path with no return. | End `func f() -> Int` without returning; `spawn("a") { if c { return 1 } }`. | emitted |
| E0294 | `IRON_ERR_PTR_ADDRESS_NOT_UNCHECKED` | Address-of cannot create an unchecked pointer. | Initialize `*unchecked Int` with `x`. | emitted |
| E0295 | `IRON_ERR_PTR_ARITH_CHECKED` | Pointer arithmetic helper requires an unchecked pointer. | Pass `*Int` to `Ptr.offset`. | emitted |
| E0383 | `IRON_ERR_OPAQUE_POINTER` | An access or arithmetic operation on an opaque unchecked pointer. | Read `p.field` through `*unchecked Void`, or call `Ptr.offset(p, 1)` on it. | emitted |
| E0384 | `IRON_ERR_CAPS_EXCEEDED` | A function, or the initializer of a global, can use a capability that its `//iron:caps`, its object's or the package's `caps`, or the program's `[vendor.NAME] caps`, does not allow; reported at the call that adds it. | `//iron:caps none` above a function that calls `println`. | emitted |
| E0385 | `IRON_ERR_CAPS_HINT` | Malformed or misplaced `//iron:caps`, or a `caps` in `iron.toml` that is not a capability list. | `//iron:caps disk`; `//iron:caps none` above an `extern func`. | emitted |
| E0386 | `IRON_ERR_GUARD_STORED` | A lock guard kept anywhere but a local, a parameter or a temporary: its lock would have no place to be released (manual 7.3). | `object Holder { val g: MutexGuard[Int] }`; `func take(m: Mutex[Int]) -> MutexGuard[Int]`; `[m.lock()]`. | emitted |
| E0387 | `IRON_ERR_LOCK_HELD` | A lock taken while a guard of it, named and in scope or unnamed in the same full expression, is still held: locks are not reentrant (manual 7.3). | `println("{m.lock().get()} {m.lock().get()}")`; `val g = m.lock()` then `m.lock()` in the same block. | emitted |
| E0388 | `IRON_ERR_VOID_POSITION` | `Void` outside the positions it is allowed in (a result type, of a function or of a task as `Task[Void]`, the pointee of `*unchecked Void`, a type argument of an enum whose parameter is the whole payload of each variant using it), written or inferred, and a call that returns nothing, or the `await` of a task that returns nothing, used as a value. | `func g(x: Void) {}`, `val x: Void? = null`, `p: *Void`, `Map[String, Void]`, `val x = f()` for an `f` that returns nothing, `val x = await h` for a `Task[Void]`. | emitted |
| E0389 | `IRON_ERR_ASSIGN_TARGET` | The target of an assignment, plain or compound, is not a variable, a field or an element (#1814). | `(a, b) = pair()`, `one() = 5`, `5 = x`, `xs[0..1] = [5]`, `x + y = 5`. | emitted |
| E0296 | `IRON_ERR_PTR_ADDRESS_OF_HANDLE` | Address is taken from a `shared` or `weak` handle. | `val p: *P = owner` where `owner` is `shared P`. | emitted |
| E0297 | `IRON_ERR_RC_BAD_POSITION` | A binding uses `shared` as a modifier. | `shared val p = P()` | emitted |
| E0298 | `IRON_ERR_CLOSED_POLICY_KEYWORD` | Unsupported lifecycle keyword is used. | `pool P()` | emitted |
| E0299 | `IRON_ERR_WEAK_RC_DEREF` | Weak reference is used without calling `.shared()`. | Read `weak_handle.x`. | emitted |
| E0300 | `IRON_ERR_WEAK_RC_DOWNGRADE_NOT_RC` | `.weak()` receiver is not a `shared` value. | `P().weak()` | emitted |
| E0301 | `IRON_ERR_RC_IN_ARENA` | Reference-counted allocation appears in an arena block. | Use `shared P()` inside `in arena`. | emitted |
| E0302 | `IRON_ERR_SHARED_OF_OPTIONAL` | `shared` is applied to an optional value: the result would be a handle to the optional, not the optional handle `shared P?`. The help gives the rewrite with the binding's name, `if x != null { shared x }`, or says to bind the value first. | `shared x` where `x: P?`. | emitted |
| E0303 | `IRON_ERR_INIT_ON_VALUE` | An `init`, anonymous or named, is called on a value that exists. An init writes every field without releasing what it held and is not counted as a change of the object; a value is replaced by assignment. | `p.init(2)`, `self.init(0)` in a method, `xs[0].named(1)`, `P.init(p, 2)`. | emitted |
| E0304 | `IRON_ERR_PATCH_BUILTIN_IMPL` | A patch of a built-in type (`Int`, `Int32`, `Float`, `Bool`, `String`) declares `impl`. An interface value holds an object, so a value of the type would never convert to the interface (#1512). | `patch object String impl Shouty { }` | emitted |
| E0309 | `IRON_ERR_DUPLICATE_MATCH_ARM` | Match repeats an already listed arm. | Two `Color.Red` arms. | emitted |
| E0310 | `IRON_ERR_INVALID_CAST` | Requested conversion is not supported. | Convert an object with `Int(p)`. | emitted |
| E0311 | `IRON_ERR_CAST_OVERFLOW` | Constant conversion is out of range. | `Int8(300)`. | emitted |
| E0312 | `IRON_ERR_INDEX_OUT_OF_BOUNDS` | Constant index is outside a fixed collection. | Read `[1, 2][3]`. | emitted |
| E0313 | `IRON_ERR_INVALID_SLICE_BOUNDS` | Constant slice bounds are invalid. | Slice `xs[3..1]`. | emitted |
| E0314 | `IRON_ERR_POSSIBLY_UNINITIALIZED` | `var` may be read before assignment. | `var n: Int` then print `n`. | emitted |
| E0315 | `IRON_ERR_MUST_END_OPEN` | A value whose type the library wants ended by a call (a `JsonStream` by `finish()`) can end without it: on some way out of its block, by being given another value, where it is made and not bound, or in a `heap` or leaked value. | `var r = JsonReader.stream(text)`, then an early `return` before `r.finish()`. | emitted |
| E0316 | `IRON_ERR_MUST_END_RESULT` | The result of that call is not used. Takes the place of W0620, since `val _ =` is not a way out here. | `r.finish()` as a statement. | emitted |
| E0317 | `IRON_ERR_MUST_END_AFTER` | The value is used after that call, or the call is made on a parameter or a capture, which the function does not own. | `try r.finish()`, then `r.int_or(0)`. | emitted |
| E0318 | `IRON_ERR_MAIN_RESULT` | `main` declares a result type. Nothing receives the value: the process ends with status 0 when `main` returns, and `OS.exit` gives another status (#1986). | `func main() -> Int { return 3 }` | emitted |
| E0320 | `IRON_ERR_CROSS_MODULE_PRIVATE` | Another file uses a non-public declaration, or a program uses a name private to the standard library (`src/analyzer/stdlib_private.c`). | Call a private function from a sibling file; read `handle` of a `Pool`. | emitted |
| E0321 | `IRON_ERR_STANDALONE_METHOD_FORM` | Removed `func Type.method` form is used, in a program or in the standard library. | `func Point.move() {}` | emitted |
| E0322 | `IRON_ERR_UNSUPPORTED_TYPE_TEST` | `is` test uses an unsupported type pair. | Test a primitive against an unrelated type. | emitted |
| E0323 | `IRON_ERR_MATCH_SUBJECT_UNSUPPORTED` | Match subject type is unsupported. | Match on `String`. | emitted |
| E0324 | `IRON_ERR_LAMBDA_PARAM_TYPE` | Lambda parameter or return type cannot be inferred here. | Store `func(x) {}` without an expected function type; `xs.map(func(x) { return x })`. | emitted |
| E0325 | `IRON_ERR_AWAIT_TWICE` | Spawn handle was already awaited or moved. The related location shows a prior use. | `await task` twice. | emitted |
| E0326 | `IRON_ERR_POOL_UNSUPPORTED` | Worker pool argument has the wrong type. | `spawn("x", 1) {}` | emitted |
| E0327 | `IRON_ERR_DROP_BINDING_UNINIT` | Drop-capable binding may be uninitialized at scope exit. | Conditionally initialize a value with `drop`. | emitted |
| E0328 | `IRON_ERR_LIST_IMPLICIT_COPY` | A collection, an interface value, or a value holding one would be copied implicitly (given a second owner from a binding, parameter, field or element), or a capture or call would alias a collection's storage. `x.copy()` is the explicit copy; the language server offers it as a quick fix. | Bind an existing list, a row of a nested list or an interface value to another name. | emitted |
| E0329 | `IRON_ERR_UNORDERED_POSITION` | Unordered list is used by position: indexed, or a method that needs a position is called. | Read `xs[0]` or call `xs.pop()` on `[I, unordered]`. | emitted |
| E0330 | `IRON_ERR_PTR_INTO_LIST` | Address is taken into movable list storage. | `val p: *Int = xs[i]` for a growable list. | emitted |
| E0331 | `IRON_ERR_ARRAY_EXT_BODY` | User list extension has a body where only intrinsic stubs are allowed. | `func [T].extra() {}` | emitted |
| E0332 | `IRON_ERR_NESTED_PATTERN` | Nested refutable enum pattern is unsupported. | `Outer.A(Inner.B(x))`. | emitted |
| E0333 | `IRON_ERR_CTOR_SPELLING` | Removed `.new` constructor spelling is used. | `Channel.new(4)`. | emitted |
| E0334 | `IRON_ERR_NOT_STRINGABLE` | Interpolated value has no text representation. | Interpolate an object without readonly `to_string`. | emitted |
| E0335 | `IRON_ERR_LOOP_JUMP_OUTSIDE` | `break` or `continue` has no legal enclosing loop. | Put `break` in a lambda nested in a loop. | emitted |
| E0336 | `IRON_ERR_RETURN_IN_DEFER` | `return` appears directly in deferred work. | `defer { return }` | emitted |
| E0337 | `IRON_ERR_USE_AFTER_TAKE` | A local binding is used after `take()` moved its value out, on every path to the use or on some. | `val t = s.take()` then `s.area()`. | emitted |
| E0338 | `IRON_ERR_TAKE_SOURCE` | `take()` names a value that cannot be moved from where it is, or an optional place that cannot be assigned there. | `p.take()` on an interface parameter. | emitted |
| E0339 | `IRON_ERR_LIBRARY_INTERFACE` | A type of the program implements an interface that the stub of a library declares: the library's archive was built without the type. | `object Mine impl Counter` with `Counter` from a library used through its `.iron-stub`. | emitted |
| E0340 | `IRON_ERR_TRY_NOT_RESULT` | `try` is applied to a value that is not a `Result`. | `try count()` for a `count` that returns `Int`. | emitted |
| E0341 | `IRON_ERR_TRY_OPTIONAL` | `try` is applied to an optional: absence is not an error and is tested, not propagated. | `try xs.first()` for a `T?`. | emitted |
| E0342 | `IRON_ERR_TRY_NO_RESULT_RETURN` | `try` where the `Err` has nowhere to go: the enclosing function (the innermost lambda) does not return a `Result`, or it is `main`, an `init`, `drop` or `copy` body, a `spawn` body, a `parallel for` body or the initializer of a global. | `func f() -> Int { return try g() }` | emitted |
| E0343 | `IRON_ERR_TRY_ERROR_TYPE` | `try` on a `Result[T, E1]` in a function that returns a `Result[U, E2]`: the error is returned as it is, so the two error types must be the same. | `try read()` with `Result[Int, IoError]` in a function that returns `Result[Int, ParseError]`. | emitted |
| E0344 | `IRON_ERR_TRY_IN_DEFER` | `try` appears in a `defer` body, which runs while its scope exits and cannot return. | `defer { try close() }` | emitted |
| E0345 | `IRON_ERR_GLOBAL_INIT_CYCLE` | Global initialization dependency graph has a cycle. | `val a = b` and `val b = a`. | emitted |
| E0346 | `IRON_ERR_LIST_CHANGED_IN_LOOP` | A `for` loop body adds to, removes from or replaces the list it iterates (a lambda in the body is covered by the loop's run-time pin instead; an element replaced where it is is E0377). | `for x in xs { xs.push(x) }` | emitted |
| E0347 | `IRON_ERR_TRY_POSITION` | `try` in a position whose order of evaluation the code generator does not keep yet, or to the right of a string, list or object operand that the tried call could change; reported when the program is built, not by `check`. | `xs[next()] = try g()`, `f(heap P(1), try g())`, `label(o.symbol, try price(o))`. | emitted |
| E0350 | `IRON_ERR_STATIC_ON_VALUE` | Static function is called through a value. | `value.parse(text)` for a static `parse`. | emitted |
| E0351 | `IRON_ERR_METHOD_ON_TYPE` | Instance method is called through a type. | `Point.move()` when `move` uses `self`. | emitted |
| E0352 | `IRON_ERR_IFACE_STATIC_MISMATCH` | Interface and implementor disagree about `static`. | Static interface function implemented as a method. | emitted |
| E0353 | `IRON_ERR_IFACE_SIGNATURE` | Interface and implementation signatures differ. | Implement `f(Int)` as `f(String)`. | emitted |
| E0354 | `IRON_ERR_IFACE_VALUE_CALL` | Interface value cannot dispatch a static or Self-dependent function. | Call a static interface function through `i: I`. | emitted |
| E0355 | `IRON_ERR_CONSTRAINT_NO_STATIC` | Generic constraint declares no requested static function. | Call `T.parse()` without such a constrained member. | emitted |
| E0356 | `IRON_ERR_GENERATED_ONLY` | Compiler-only member name is used by source code. | Call or declare `__fields`. | emitted |
| E0357 | `IRON_ERR_REFLECTION_CONTEXT` | Reflection form is used outside a compile-time field expansion. | `v.(f)` outside `comptime for f in fields(T)`, or `Fields[T]` outside an opted-in generated implementation. | emitted |
| E0358 | `IRON_ERR_REFLECTION_TYPE` | `fields(T)` or `Fields[T]` names a type that is not a concrete object. | `comptime for f in fields(Int)`. | emitted |
| E0359 | `IRON_ERR_COMPTIME_CONDITION` | `comptime if` condition is not a reflection-time constant. | `comptime if x > 0` with a runtime `x`. | emitted |
| E0360 | `IRON_ERR_COMPTIME_MATCH` | No `comptime match` arm applies to the concrete type. | `comptime match T { Int -> ... }` instantiated with `String` and no `else`. | emitted |
| E0361 | `IRON_ERR_FIELDS_DEFAULT` | `Fields[T]` cannot give every field a safe initial value. | A recursive required field whose type has no zero-argument init. | emitted |
| E0362 | `IRON_ERR_SIMD_LANE_COUNT` | A vector constructor needs one argument per lane. | Give three arguments to `Simd[UInt32, 4]`. | emitted |
| E0363 | `IRON_ERR_SIMD_DIVISION` | Division requires floating-point vector lanes. | Divide two `Simd[UInt32, 4]` values. | emitted |
| E0364 | `IRON_ERR_SIMD_SHUFFLE` | A shuffle index must be constant and in range. | Select a lane using a runtime index in `Simd.shuffle`. | emitted |
| E0365 | `IRON_ERR_SIMD_CONVERT` | The vector shapes are incompatible for the conversion. | Bitcast 16 bytes to a 32-byte type. | emitted |
| E0366 | `IRON_ERR_SIMD_TARGET` | A target declaration or call requires unavailable features. | Call a v3-only function from baseline code. | emitted |
| E0367 | `IRON_ERR_SIMD_ABI` | A wide vector crosses a target feature boundary. | Pass a 32-byte vector to a multiversion entry point. | emitted |
| E0368 | `IRON_ERR_ALIGN_VALUE` | `//iron:align` is invalid or cannot be honored. | Alignment 3, or below the natural alignment. | emitted |
| E0369 | `IRON_ERR_VIEW_ESCAPE` | A borrowed view escapes its block. | Store a view in an object field or return it. | emitted |
| E0370 | `IRON_ERR_VIEW_SOURCE` | A view's borrowed source is invalid or changed. | Mutate the source list while the view is live. | emitted |
| E0371 | `IRON_ERR_SIMD_SHAPE` | The lane type or count is invalid for this vector or mask. | Declare `Simd[UInt8, 3]`. | emitted |
| E0372 | `IRON_ERR_SIMD_CONDITION` | A lane mask requires a reduction before use as a condition. | Write `if a == b` for two vectors. | emitted |
| E0373 | `IRON_ERR_BORROW_CONFIG` | The borrow-check enforcement settings contradict each other or are invalid. | `//iron:borrow` and `//iron:noborrow` above one function; `borrow_check = "yes"` or `elide_checks = "yes"` in `iron.toml`. | emitted |
| E0374 | `IRON_ERR_BORROW_RAW_MEMORY` | Raw memory or a direct `extern` call outside a `//iron:noborrow` function. | Call `Box.unwrap()` or an `extern func` in a function compiled with `--borrow-check`. | emitted |
| E0375 | `IRON_ERR_BORROW_CONSUMED` | A binding is used after it was freed, or freed twice, or freed while a closure that uses it may still run (also one a callee keeps); a task handle, in a local, a field or a list element, is used after `await` or `take()`; a `Box` is unwrapped after `free()`. | `free buf` then `buf.id` in a function compiled with `--borrow-check`. | emitted |
| E0376 | `IRON_ERR_BORROW_OUTLIVES` | A pointer, or a value holding one, is used or returned after the storage it points to is gone (a local's block ended, a `free`, an arena reset, the call a list element was lent to returned, the only handle to a `shared` object was replaced), or is stored in storage of the caller that outlives it; a closure that a call runs resets an arena the callee still uses; an arena is restored to a save point of another arena. | `p = inner` in a block, then `p.value` after it, in a function compiled with `--borrow-check`. | emitted |
| E0377 | `IRON_ERR_BORROW_STRUCTURAL` | A list is added to, removed from or replaced, directly or by a function that is called, while a `for` loop over it runs or a call holds a pointer to one of its elements; a map or set loses entries in a loop over it; a pointer into a nullable or an interface variable is used after the variable was set to a value that may be null, or replaced; an interface variable is assigned by a closure that a method called on it runs; the subject of a `match` is replaced while an arm reads its payload in place (reported on every build, with or without the borrow checker, when the subject is a variable or a path of fields); an operand is used in place through a path of fields that a null check or a type test narrowed, or through a `var` parameter that a null check narrowed, and a later operand of the same operation may replace the field or assign the caller's variable, or a narrowed `var` of the function is used in place and a later operand gives it to a `var` parameter of an optional type (reported on every build; an operand given by address counts as used in place, #2806); an element that owns memory, a part of it that does, or a list, map or set stored in it is replaced or changed while a `for` loop over its list or array runs (reported on every build when a statement of the loop body does it, #1538), or the variable of such a loop is read after, or lent to, a call that may change its element through an interface, a function value, a function without a body or a `shared` handle (#2135). | `for x in self.items { self.items.push(x) }` in a function compiled with `--borrow-check`. | emitted |
| E0378 | `IRON_ERR_BORROW_LONG_LIVED` | A value that borrows from a local (a pointer, a value or a closure holding one) is stored in a global or in a `shared` object, or passed to a function that keeps its argument in such a place. | `saved = x` with `saved` a global and `x` a local, in a function compiled with `--borrow-check`. | emitted |
| E0379 | `IRON_ERR_BORROW_NOT_SENDABLE` | A task captures, a channel receives, or a call forwards to a task a value that cannot cross threads; or a captured `var` is written while the other thread may use it; or a `shared` handle taken from a lock guard may outlive the guard, or is written through a read guard. | A `spawn` that is not awaited reads `p`, a `*P` to a local, in a function compiled with `--borrow-check`. | emitted |
| E0380 | `IRON_ERR_BORROW_GLOBAL_RACE` | A task writes a mutable global, or reads one that a function writes, without a lock, itself or through a function it calls; or it calls a function that must run on the main thread (`main-thread`); or it calls a function value it cannot follow whose type is not `threadsafe func`, itself or through a function it calls (`calls-unfollowed`). | `hits = hits + 1` on a global `var` in a `spawn` body, or a call there to a function that does it, in a function compiled with `--borrow-check`. | emitted |
| E0381 | `IRON_ERR_BORROW_STRICT_CALL` | A call in a function checked as `strict` can reach a function that is not verified and not enforced, or uses a part of an interface value where it is and may run code that replaces the value (#3447). | With `--borrow-check=strict`, a call to a function of a vendored package whose `borrow_check` is off and which uses a value after `free`. | emitted |
| E0382 | `IRON_ERR_BORROW_SUMMARY` | `//iron:summary` outside the standard library and library stubs: summaries are inferred for Iron code and declared only by the standard library. In those, a malformed or misplaced summary; a stub's stamp that is malformed or misplaced; `//iron:changes` or `//iron:clashes` that is not above a function of a stub, and a `//iron:clashes` line that cannot be read. | `//iron:summary name>result` above a program's own `extern func`; in the standard library, an item naming a parameter the function does not have; `//iron:stamp verified` in a source file. | emitted |
| E0392 | `IRON_ERR_BORROW_RATCHET` | Under `iron check`, the package's own code has fewer verified or fully verified functions than `min_verified` / `min_fully_verified` in `[borrow]`; as a note, more, with the offer to raise them; `iron.toml` could not be written by `--update-ratchet`. | `min_verified = 12` while a function lost its stamp and 11 remain verified. | emitted |
| E0393 | `IRON_ERR_BORROW_VOUCH_REASON` | A `//iron:noborrow` of the package's own code without a reason when `vouch_reasons = true`, or naming no issue when `vouch_reasons = "issue"`. As a note under `iron check`, a vouch written since the base revision. | A bare `//iron:noborrow` above a function with `vouch_reasons = true`. | emitted |
| E0394 | `IRON_ERR_BORROW_VOUCH_UNNEEDED` | Under the ratchet, a `//iron:noborrow` on code the checker finds nothing in. | `//iron:noborrow` above a function that only reads its arguments, with `min_verified` set. | emitted |
| E0395 | `IRON_ERR_VAR_PARAM_FUNC_VALUE` | A function with a `var` parameter is used as a value, or a lambda declares a `var` parameter: a function type carries no `var`, so a call through the value would pass a copy. | `val f = drain` with `func drain(var xs: [Int])`; `func(var xs: [Int]) { }` | emitted |
| E0396 | `IRON_ERR_MATCH_ARM_TYPES` | The arms of a match that gives a value give different types: without a declared type the first arm that gives a value decides, and a later arm is not assignable to it (#2036). | `val a = match s { Side.Buy -> 1 Side.Sell -> "x" }` | emitted |
| E0397 | `IRON_ERR_MATCH_ARM_NO_VALUE` | An arm of a match that gives a value ends in a statement or is empty, or no arm gives a value (#2036). | `val a = match s { Side.Buy -> { val k = 1 } Side.Sell -> 2 }`; `val e = match s { Side.Buy -> return 1 Side.Sell -> return 2 }` | emitted |
| E0398 | `IRON_ERR_MATCH_VALUE_PLACE` | A match gives a value where it cannot: the right operand of `and` / `or`, a `while` or `elif` condition, a deferred expression, a global's initializer (#2036). | `while match s { Side.Buy -> true Side.Sell -> false } { }` | emitted |
| E0399 | `IRON_ERR_MATCH_VALUE_ORDER` | A statement evaluates something before a value match in it that the match, which runs first, could change: a call, an element read, an operator, a binding the match may assign, a by-value receiver (#2036). | `val a = two(bump(), match s { Side.Buy -> 1 Side.Sell -> 2 })` | emitted |
| E0348 | `IRON_ERR_TYPE_TEST_NOT_NARROWED` | A field or method of `T` is used on a binding that `x is T` does not narrow, because code the block cannot see can replace it: a global `var`, a `var` a closure captures, or a `var` parameter of interface type (it names the caller's variable, which any call or write through another name may replace). Every mode. | `func go(var a: Shape) { if a is Circle { println(a.r) } }` | emitted |
| E0390 | `IRON_ERR_BORROW_CONTRACT` | A public function's body does more with what it is given than its contract in `iron.borrow` states, no longer does a `replaces` its contract states, or has a lower stamp than the contract. As a note: the body does less than its contract, a public function has no contract, or the file states one for a function that is gone. | Edit `Slot.set` to keep its argument (`self.p = x`) while `iron.borrow` says `Slot.set(x: *P) verified full`. | emitted |
| E0391 | `IRON_ERR_BORROW_CONTRACT_FILE` | `iron.borrow` has a line the compiler does not write, cannot be read or written, or, under `iron check`, is out of date: written for other borrow rules, or differing from the package's public functions. | `iron check` after a body edit that narrows a contract, or after a compiler update that bumps the borrow rules. | emitted |
| E0400 | `IRON_ERR_LOWER_UNSUPPORTED` | Lowering received an unsupported analyzed construct. | Compiler bug while lowering a valid AST node. | emitted |
| E0401 | `IRON_ERR_LOWER_UNRESOLVED_IDENT` | Reserved lowering check for unresolved identifiers. | No current trigger. | reserved |
| E0402 | `IRON_ERR_LOWER_INVALID_ASSIGN` | Lowering received an assignment whose target is not a place (a compiler bug: the type checker rejects these with E0389). | None while E0389 holds. | emitted |
| E0403 | `IRON_ERR_LOWER_INVALID_MATCH` | Reserved lowering check for invalid match forms. | No current trigger. | reserved |
| E0404 | `IRON_ERR_LIBRARY_VERSION` | The stub of a library states another version of the generated C interface (`-- iron-stub-abi`) than this compiler has, or none: its archive passes arguments or lays out values differently, so a call into it would read the wrong bytes (#2824). Build the library again. | A program built with the archive and the stub that an older compiler made. | emitted |
| E0501 | `IRON_ERR_WEB_AWAIT` | Web target reaches an `await`. | Build a program that awaits a task with `--target=web`. | emitted |
| E0502 | `IRON_ERR_WEB_TOP_LEVEL_LOADER` | Web target loads a raylib asset during global initialization. | Initialize a global with `LoadTexture` for the web target. | emitted |
| W0600 | `IRON_WARN_SPAWN_NO_HANDLE` | Old warning for detached spawn. | No current trigger; detached spawn is intentional. | retired |
| W0601 | `IRON_WARN_NARROWING_CAST` | Conversion to an integer type that lacks some values of the source type, of a value not known to fit: a narrower type, an unsigned type for a signed value, or a signed type of the same width for an unsigned value (manual 2.9, #2460). | Convert an `Int` parameter to `Int8`, or to `UInt64`, without comparing it with the bounds first. | emitted |
| W0603 | `IRON_WARN_POSSIBLE_OVERFLOW` | Arithmetic may overflow the destination type. | Add run-time `Int8` values. | emitted |
| W0604 | `IRON_WARN_SPAWN_DATA_RACE` | Spawn may share mutable data without synchronization. In a borrow-checked function E0379 replaces it. | Capture a mutable outer binding in a spawn. | emitted |
| W0605 | `IRON_WARN_ARENA_NONTRIVIAL_DTOR` | Arena allocation skips a non-trivial destructor. | Arena-allocate an object owning a String. | emitted |
| W0606 | `IRON_WARN_FORGOTTEN_FREE` | Heap allocation is never freed or leaked. | Bind `heap P()` and let the binding leave scope. | emitted |
| W0607 | `IRON_WARN_UNREACHABLE_FREE` | A `free` is reached with the value already freed. | Write `free p` twice. | emitted |
| W0610 | `IRON_WARN_DOC_COMMENT_TRUNCATED` | Documentation comment exceeds the stored line limit. | A `///` line longer than 8192 bytes. | emitted |
| W0611 | `IRON_WARN_UNUSED_IMPORT` | Import is never referenced. | `import math` without using `Math`. | emitted |
| W0612 | `IRON_WARN_REDUNDANT_CAST` | Conversion leaves the type unchanged. | Convert an `Int` to `Int`. | emitted |
| W0613 | `IRON_WARN_UNUSED_VAR` | Mutable local is never reassigned. | `var n = 1` followed only by reads. | emitted |
| W0614 | `IRON_WARN_UNUSED_VAR_PARAM` | `var` parameter is never mutated. | Declare `func f(var n: Int)` and only read `n`. | emitted |
| W0615 | `IRON_WARN_CONSTANT_TYPE_TEST` | Type test result is known statically. | Test an `Int` binding with `is Int`. | emitted |
| W0616 | `IRON_WARN_NULL_COMPARE_NEVER` | Null comparison on a non-nullable value is constant. | Compare `n: Int` with `null`. | emitted |
| W0617 | `IRON_WARN_UNKNOWN_IRON_HINT` | Compiler hint is unknown or does not apply to that declaration. | Put `//iron:fusable` above a function. | emitted |
| W0618 | `IRON_WARN_FUSIBLE_HINT_UNMET` | `//iron:fusible` is on a function that has an effect or can panic. | A `//iron:fusible` function that prints. | emitted |
| W0619 | `IRON_WARN_BORROW_EMPTY_LIST` | Read from a list known to be empty after `take()` or `clear()`. | With borrow checking on, read `xs[0]` immediately after `xs.take()`. | emitted |
| W0620 | `IRON_WARN_RESULT_DISCARDED` | A `Result` that nothing reads: the `Err` it may carry is dropped. It is used as a statement, returned by a task that nothing awaits, or held by a local name that is never read. | `IO.remove(path)` on a line of its own; `spawn("a") { return f() }` for an `f` that returns a `Result`; `val r = f()` and no use of `r`. | emitted |
| W0621 | `IRON_WARN_NO_EFFECT` | A statement is an expression that does nothing: a comparison, whatever its operands are, or a value that nothing in it calls, constructs, allocates or waits for. An element, a slice, a read through a pointer and a division that stand alone are not reported, since each can stop the program. | `x == y` or `x + 1` on a line of its own. | emitted |
| W0625 | `IRON_WARN_BORROW_CONTRACT_STALE` | `iron.borrow` is out of date (`E0391` under `iron check`); also a vendored package's contract file written for other borrow rules. | `iron build` after a body edit that narrows a contract. | emitted |
| W0630 | `IRON_WARN_SIMD_EMULATED` | A byte-table lookup uses scalar emulation for the selected target. | Call `lookup` with `--simd=off` or in a baseline x86-64 kernel. | emitted |
| W0631 | `IRON_WARN_INLINE_NOT_HONORED` | `//iron:inline` cannot be honored. | A recursive function marked `//iron:inline`. | emitted |
| W0632 | `IRON_WARN_LAYOUT_OVERRIDE` | The layout requested for a list differs from the layout the compiler would use for an implementor. | Build a list of interface values with `layout: soa` when the compiler would store whole objects. | emitted |
| E0700 | `IRON_ERR_WEB_MULTIPLE_MAIN_LOOPS` | Web build has a second frame loop. | Write `while not Window.should_close()` twice in `main`. | emitted |
| E0701 | `IRON_ERR_WEB_NON_CANONICAL_MAIN_LOOP` | A loop of a web build asks `Window.should_close()` and is not `while not Window.should_close()`. | `while not done and not Window.should_close()`. | emitted |
| E0702 | `IRON_ERR_WEB_NESTED_MAIN_LOOP` | Frame loop of a web build is inside another loop, or a block that has to stay open between frames. | Put it inside a `while`, or inside `in arena`. | emitted |
| E0703 | `IRON_ERR_WEB_MAIN_LOOP_WRONG_FUNCTION` | Frame loop of a web build is outside `main`. | Write it in a function that `main` calls. | emitted |
| E0820 | `IRON_ERR_READONLY_MEMORY` | Readonly-memory rule is violated. | Mutate memory reachable only through a readonly path. | reserved |
| E0900 | `IRON_ERR_LIR_MISSING_TERMINATOR` | LIR block has no terminating instruction. | Compiler bug: block ends without return or branch. | emitted |
| E0901 | `IRON_ERR_LIR_INVALID_BRANCH_TARGET` | LIR branch names an invalid block. | Compiler bug: branch target is out of range. | emitted |
| E0902 | `IRON_ERR_LIR_USE_BEFORE_DEF` | LIR value is used before definition. | Compiler bug: instruction reads a later temporary. | emitted |
| E0903 | `IRON_ERR_LIR_INSTR_AFTER_TERMINATOR` | LIR instruction follows a terminator. | Compiler bug: instruction follows return. | emitted |
| E0904 | `IRON_ERR_LIR_NO_ENTRY_BLOCK` | LIR function has no entry block. | Compiler bug: function contains zero blocks. | emitted |
| E0905 | `IRON_ERR_LIR_RETURN_TYPE_MISMATCH` | LIR return value has the wrong type. | Compiler bug: String returned from an Int function. | emitted |
| E0906 | `IRON_ERR_LIR_PHI_TYPE_MISMATCH` | LIR phi inputs have incompatible types. | Compiler bug: phi combines Int and String. | emitted |
| E0907 | `IRON_ERR_LIR_CALL_TYPE_MISMATCH` | LIR call arguments disagree with the callee. | Compiler bug: LIR call passes wrong argument type. | emitted |
| E0950 | `IRON_ERR_HIR_NULL_POINTER` | HIR contains a required null node or pointer. | Compiler bug: null expression in a statement. | emitted |
| E0951 | `IRON_ERR_HIR_USE_BEFORE_DEF` | HIR value is used before its definition. | Compiler bug: HIR identifier precedes its binding. | emitted |
| E0952 | `IRON_ERR_HIR_DUPLICATE_BINDING` | HIR scope contains duplicate bindings. | Compiler bug: lowering inserts one binding twice. | emitted |
| E0953 | `IRON_ERR_HIR_TYPE_MISMATCH` | Reserved HIR type consistency check. | No current trigger. | reserved |
| E0954 | `IRON_ERR_HIR_ARG_COUNT_MISMATCH` | Reserved HIR call-arity check. | No current trigger. | reserved |
| E0955 | `IRON_ERR_HIR_INVALID_SCOPE` | Reserved HIR scope consistency check. | No current trigger. | reserved |
| E0956 | `IRON_ERR_HIR_MISSING_RETURN_VALUE` | Reserved HIR return-value check. | No current trigger. | reserved |
| E0957 | `IRON_ERR_HIR_STRUCTURAL` | HIR has another structural invariant violation. | Compiler bug: malformed HIR node shape. | emitted |

## Allocating a code

Before adding a diagnostic, choose an unused number in the range map in
`src/diagnostics/diagnostics.h`, add its definition there, add exactly one row
above, and add a regression test that triggers it. Do not recycle retired or
reserved numbers.
