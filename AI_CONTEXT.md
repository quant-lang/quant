# AI_CONTEXT.md - Working with the Quant Compiler

This file describes Quant's language semantics and compiler architecture as implemented.
It is written for LLMs to avoid wrong assumptions when generating or analyzing Quant code.

---

## 1. Language Model

Quant is an imperative, statically-typed systems language. Syntax uses C-like braces and semicolons.

- All variables require explicit type annotations: `i32 x = 5;`
- All functions require an explicit return type (`void` or the actual type).
- No type inference for variables or return types.
- Structs support deterministic RAII with `@ctor` and `@dtor`. There is no garbage collector.
- Memory is managed via regions (arena) and explicit heap calls.
- `str` is an alias for `*char`; `char` is an alias for `u8`. Both are real
  pointers in the type system: a string literal fits any `*char` binding, `str`
  can be indexed, passed to a `*char` parameter and measured with `sizeof`.
- String literals live in read-only memory and carry no length; `mut` does not
  make them writable.

Integer literals default to `i32` (or `u64` when the value exceeds `INT64_MAX`); an explicit suffix (`i8`..`u64`, or plain `u`/`U` for `u32`) overrides that. Float literals default to `f64`. Boolean literals are `true`/`false` of type `bool`.

---

## 2. Type System

### Built-in Types

| Type     | Size                 | Notes                                    |
|----------|----------------------|------------------------------------------|
| void     | 0                    | no value                                 |
| bool     | 1 byte (stored as 8-byte qword) | boolean            |
| i8       | 1 byte               | signed byte                              |
| i16      | 2 bytes              | signed short                             |
| i32      | 4 bytes              | signed int (default for int literals)    |
| i64      | 8 bytes              | signed long                              |
| u8       | 1 byte               | unsigned byte, also `char` alias         |
| u16      | 2 bytes              | unsigned short                           |
| u32      | 4 bytes              | unsigned int                             |
| u64      | 8 bytes              | unsigned long                            |
| f32      | 4 bytes              | float                                    |
| f64      | 8 bytes              | double (default for float literals)      |
| str      | 8 bytes              | alias for `*char`                        |
| char     | 1 byte               | alias for `u8`                           |
| *T       | 8 bytes              | pointer to T                             |
| &T       | 8 bytes              | reference to T                           |
| nullptr  | 8 bytes              | null pointer value                       |

### Struct field layout

Each scalar or pointer field occupies one eight-byte slot. Struct fields occupy
their full inline layout in declaration order. Empty structs occupy one slot.
Use `struct_base_offset` and `struct_flat_offsets` for access and transfers.

### Enums

C-style enums with `i32` values starting at 0. Variants are scoped: use `Color::Green`; a bare variant name is an error. Enums are compile-time only - they produce no IR.

---

## 3. Mutability

- Variables are **immutable by default**. Use `mut` to make them mutable.
- Immutable variables **must be initialized** at declaration.
- `mut` parameters: `void foo(mut i32 x)` - the parameter can be reassigned inside the function.
- Struct fields can be `mut`: `mut i32 val;`
- Assignment to immutable variables is a compile error.
- Enum variant variables are immutable and store their value at compile time.

### @init

`AttrEvaluator` lowers scalar `@init` to a zero initializer. Aggregate
markers let semantic analysis treat all fields as initialized. IR generation
applies field defaults and zeroes remaining scalar slots on direct local
construction. Empty literals always ignore defaults. Definite initialization
checks still apply to ordinary unmarked struct locals.

---

## 4. Nullability

- `nullptr` can only be stored in pointer variables (`*T`), never in references (`&T`).
- Once a pointer variable has held `nullptr`, the compiler marks it as **"maybe null" forever**, even if later assigned a non-null value.
- A "maybe null" pointer **cannot be converted to a reference** - this is a compile error.
- Pointer function parameters are always considered "maybe null" (callers can pass `nullptr`).
- `alloc()`, `heap_malloc()`, and `heap_realloc()` are known non-null.
- `&x` (address-of) is known non-null.
- Other pointer expressions (struct fields, index results, casts, function returns) are conservatively treated as nullable.

```
*i32 p = nullptr;
p = alloc(i32, 1);  // p is still "maybe null"
&r = p;             // ERROR: cannot convert nullable pointer to reference
```

---

## 5. Pointers and References

Both `*T` and `&T` are 8 bytes.

### Pointers (*T)

- Can hold `nullptr`.
- Indexing: `p[i]` - only valid on pointer types.
- Pointer arithmetic: not directly supported. Use `as!` to manipulate address values.
- Only heap-allocated or region-allocated memory should be pointed to.

### References (&T)

- Cannot hold `nullptr` (enforced by nullability analysis).
- Auto-dereferenced for field access and indexing.
- Can be reassigned (if `mut`): `mut &Point r = &a; r = &b;`
- Cannot be taken to builtin value types (`i32`, `bool`, `f64`, etc.).
- Can be taken from: structs, pointers, other references.

```
Point p = {10, 20};
&r = &p;    // ok
r.x;        // auto-dereferenced
```

### Interop

`*T` and `&T` of the same pointed type are assignment-compatible. But nullability blocks conversion to `&T`.

---

## 6. Regions and Memory

### Regions

```
region r {
    *void p = alloc(32);         // untyped: returns *void
    *i32 arr = alloc(i32, 10);   // typed: returns *i32, 10 elements
}
// All pointers from this region are dead.
```

- `alloc(size)` - untyped allocation (bytes), returns `*void`.
- `alloc(T, count)` - typed allocation, returns `*T`.
- Each active region has its own cleanup entry. `alloc(T, count)` constructs
  lifecycle elements in increasing index order. Destructible arrays have
  a 32-byte in-region record (previous record, type tag, address, count).
  A zero count adds no record. Runtime records cover conditional allocation
  sites and repeated execution. Counts are bounded before multiplication.
- Region-body locals snapshot the record head. Cleanup drains newer arrays
  first, then the local, then earlier records. A shared cleanup block handles
  all exits, including returns above a site reached in a previous iteration.
  `IRRegionEnd` follows element destruction. Nested regions clean up first.
- Default region size is 1 MB (hardcoded in IR generation).
- `alloc` is only valid inside a `region` block.

### Heap

The standard library provides `std::heap::heap_malloc`, `std::heap::heap_realloc`, `std::heap::heap_free`. These are separate from region memory.
Heap storage stays raw until a program wraps it. `std::string::string` and
`std::vector::vec<T>` use resetting `free()` methods from their destructors.
The vector reallocates raw bytes and its push/get API cannot own destructible
elements. Use a typed region array for those. A cast from raw storage cannot
create live owners.

### Arena allocator

`std::arena::Region` uses `mmap` or Windows virtual memory. Its destructor calls the resetting `destroy()` method. Raw bump allocations have no element hooks.

`Region::buf(size)` returns a writable string buffer: it bump-allocates
`size + 1` zeroed bytes and returns them as `str` (i.e. `*char`):

```
mut std::arena::Region r = std::arena::_create(4096);
mut str buf = r.buf(256);            // zero-filled, NUL-terminated
i64 n = std::io::read(buf, 256);
r.destroy();
```

Returns `""` on exhaustion instead of a null pointer, so the result is always a
usable `str`. The method is duplicated in `std/win/arena/arena.qu` (the Windows
`std::arena` override) and is unavailable on ZeroPoint, which has no allocator.

---

## 7. Control Flow

### if / else if / else

Conditions must be of type `bool`.

```
if (x < 10) { ... }
else if (x == 10) { ... }
else { ... }
```

### while

```
while (condition) { ... }   // condition must be bool
```

### for

`for` is **desugared to while** at parse time:

```
for (init; cond; step) { body }
```
becomes:
```
{ init; while (cond) { body; step; } }
```

**Important:** `continue` jumps to the **step expression**, executes it, then re-checks the condition. This matches C semantics.

```
for (mut i32 i = 0; i < 10; i++) {
    if (i == 3) continue;  // i IS incremented here (step runs), loop progresses
}
```

### break / continue

- `break` exits the nearest `while` or `switch`.
- `continue` jumps to the nearest enclosing loop's continue target: for a plain `while` this is the condition check; for a desugared `for` this is the step expression (the step runs, then the condition is re-checked).
- Both are checked at compile time.

### switch / case / default

```
switch (x) {
    case 1: { ... }
    case 2: { ... }
    default: { ... }
}
```

- Switch expression must be `bool`, `char` (`u8`), or integer type.
- Case values must be **compile-time constants** (literals, enum variants, or const immutable variables).
- Duplicate case values are a compile error.
- `default` is optional.
- Multiple `case` labels can share one body (C-style fallthrough).
- A switch terminates only if every branch terminates.

---

## 8. Functions

```
i32 add(i32 x, i32 y) { return x + y; }
void greet(str name) { ... }
@entry i32 main() { return 0; }
```

- Return type is always required.
- `mut` parameters: `void bump(mut i32 x)` - allows reassignment inside.
- Non-`void` functions must return on every path. A body that can fall through without a `return` is a compile error, even if another branch returns.
- `extern` functions have no body: `extern void print(str text);`
- Struct-returning functions use sret (hidden pointer as first argument).

### Methods

Methods are defined inside structs:

```
struct Counter {
    i32 count;

    void bump() {
        count = count + 1;    // bare field access, no 'self.' prefix
    }
};
```

- Methods receive a hidden `self` (pointer to struct) as the first argument.
- Inside method bodies, struct fields are in scope without prefix.
- A method can call sibling methods of the same struct directly.
- Method calls on pointers and references are auto-dereferenced: `p.method()` works.

### Overloading

Function and method overloading by parameter types is supported. Declarations with the same name but different argument types or argument counts become separate overloads. The return type is not an overload discriminator: same parameters with a different return type is a duplicate declaration error. A forward declaration and a later definition with the same parameters merge into one overload.

Calls are resolved at compile time by ranking conversions: exact match, then unsuffixed literals/widening, then pointer/reference or `nullptr`-to-pointer conversions; an implicit struct literal takes its type from the selected overload. Calls with no matching overload or with two equally good overloads are compile errors. Visibility attributes are checked for the selected overload. Overloaded calls also work in `#` compile-time expressions and inside generic functions after instantiation.

Operator overloading for structs is still not supported.

---

## 9. Structs and Methods

```
struct Point {
    i32 x;
    i32 y;

    i32 manhattan() { return x + y; }
};
```

### Initialization

```
Point p = {10, 20};        // positional field init
Point q = Point{30, 40};   // explicit type syntax
Point z = Point{};         // empty init: every field is zeroed
Point z2 = {};             // same, type comes from the declaration
use_point({1, 2});         // expected type comes from the parameter
return {1, 2};             // expected type comes from the return type
p = {1, 2};                // expected type comes from the assignment target
Wrap w = {{1, 2}, 9};      // nested `{...}` gets the field type
```

- Argument count must match field count exactly, except that `T{}` is allowed
  for any struct and means "set every field to its zero value".
- Each argument type must match the field type.
- No named initialization syntax.
- Implicit `{...}` gets its struct type only from an explicit context: variable
  declaration, call argument, return type, assignment target, or a nested
  struct field. This is not general type inference; `{}` with no such context
  is still an error.
- `T{}` does **not** run field defaults; it writes literal zeros (`0`, `false`,
  `nullptr`, `0.0`) to every leaf field, including nested structs. Field
  defaults only apply to declarations without an initializer.
- No default field values in a non-empty struct init expression (but fields can
  have defaults in declaration).
- An empty struct (`struct E {};`) is a valid type and occupies one qword slot
  so it can be addressed; `E e = E{};` is a no-op for its (absent) fields.

### Field defaults

```
struct Config {
    bool enabled = true;   // default value
};
```

### Methods on multiple structs

Multiple structs can have methods with the same name - they are distinct functions under different qualified names (`Struct::method`).

### No operator overloading

Attempting `==`, `+`, etc. on struct values produces: "Operator overloading is not supported for this type".

---

## 10. Generics

### Generic Structs

```
struct Box<T> {
    T value;

    void set(T v) { value = v; }
    T get() { return value; }
};
```

- Instantiated lazily: `Box$i32` is created only when a field is first accessed.
- Multiple type parameters: `struct Pair<A, B> { ... }`
- Generic struct methods are monomorphized per concrete instantiation.

### Generic Functions

```
T identity<T>(T x) { return x; }
```

- Call with explicit type args: `identity<i32>(42)`
- Type inference from arguments is supported.
- Each concrete instantiation becomes a separate function.
- Mangled names: `func_name$size_type` (e.g., `identity$4i32`).

### Rules

- Generic functions are only analyzed and code-generated when instantiated with concrete types.
- Generic struct methods (methods with their own type params) are **not supported** - methods inherit the struct's type params only.
- Type arguments are substituted at call sites and during instantiation.

---

## 11. Modules

### Loading and declarations

```qu
load "std::io";
load "left";
load "right";
using std::io;

void main() { println(a::first() as str); }
```

- `left.qu` and `right.qu` may both declare `module "a";`. They share
  declarations and private access. Use the declared name for qualified
  access. See `tests/module_cross_left.qu` and `tests/module_cross_right.qu`.
- A named load of `a::b` selects `a/b.qu` and matching direct parts in
  `a/b/*.qu` at the first matching root. A differently named primary
  selects only that file. An explicit `./part` or `../part` is relative
  to its importer. No implicit parent or recursive directory loads occur.
- Target-specific embedded stdlib overrides precede shared embedded sources
  and disk overrides. Disk roots are the importing directory, entry
  directory, compiler root and working directory in order.
- `ModuleManager` deduplicates canonical disk paths and embedded keys.
  Each `SourceUnit` keeps its own path, AST and load edges. The merged
  module AST follows sorted unit keys. Intra-module loads include more
  parts. Inter-module cycles are errors.
- The pipeline lowers attributes once, collects names and signatures,
  checks globals, then analyzes bodies across the graph. Matching ordinary
  prototypes and definitions work in either order. Duplicate bodies,
  conflicting return types and inconsistent visibility are errors.
- Startup visits dependencies first, then units by key and declarations
  in source order. Reads in runtime initializers must respect this order.
  Dynamic hooks run once, with reverse shutdown on normal entry return.

### Lookup and visibility

Local declarations precede the current namespace and its parents. For
`a::child::detail`, a loaded `a::child` precedes `a`. Only the nearest
scope containing a name supplies overloads. Children and siblings require
qualification or an explicit import. `using` refers to live namespace
symbols after direct lookup, innermost scope first and in import order.
Module imports span its files. Block imports end with the block. Imports
are not transitive.

`@private` restricts access to the declaring logical module, including
through `using` and generic instantiations. Submodules have no exception.
`@hide` defaults end at `@unhide` or the file boundary. Explicit visibility
overrides the default. See `docs/lang.md` under Modules.

### extern

```
extern void print(str text);
@syscall(1) extern i64 sys_write(i64 fd, str buf, i64 len);
```

- `@syscall(N)` source-level numbers follow the x86-64 Linux convention; the AArch64 backend remaps them automatically.
- On the ZeroPoint target (`--target aarch64-zeropoint`) the number N is used as-is (ZeroPoint ABI: write=0, read=1, open=10, exit=20).

---

## 12. Attributes

Syntax: `@name` or `@name(args)` before a declaration.

| Attribute  | Targets                              | Args | Description                                    |
|------------|--------------------------------------|------|------------------------------------------------|
| `@entry`   | function                             | 0    | Program entry point                            |
| `@init` | variable or field | 0 | Initialize a scalar or mark an aggregate initialized |
| `@guard`   | variable, field                      | 1    | Compile-time condition check on use            |
| `@public`  | function, variable, field, struct    | 0    | Visible outside the module                     |
| `@private` | function, variable, field, struct    | 0    | Hidden from other modules                      |
| `@hide`    | any top-level declaration            | 0    | All following declarations private by default  |
| `@unhide`  | any top-level declaration            | 0    | Reset @hide — following are public             |
| `@syscall` | function (extern only)               | 1    | Lower to a raw syscall N (remapped per target) |
| `@export`  | function                             | 1    | Fixed symbol name in object file               |
| `@import`  | function (extern only)               | 1-2  | Import from Windows DLL                        |
| `@ctor` | struct method | 0 | Run after field initialization |
| `@dtor` | struct method | 0 | Run before field destruction |
| `@onbegin` | function (inside `dynamic`)          | 0    | Called in the entry main at its start          |
| `@onend`   | function (inside `dynamic`)          | 0    | Called on all normal exits from the entry function |

### @guard

Validates a condition at compile time when the value is used (passed to a function or when a struct field is accessed). Condition must be a compile-time constant expression.

```
@guard(count > 0) mut i32 value;
value = 10;               // writes are not guarded
work(value);              // checked at compile time
```

If the condition evaluates to `false`, compilation fails with "guard failed".

### Struct lifetime and ownership

- The parser attaches method attributes to `FuncStmt`. Semantic analysis
  validates the lifecycle contract even on uninstantiated generic declarations.
  Each hook needs a separate non-generic, non-extern `void` method body
  without arguments. Direct hook calls are errors. No failure status or
  unwinding protocol exists. The compile-time evaluator cannot run hooks.
- `prepare_lifecycle` resolves concrete inline fields, including nested
  generics. Generic hooks are instantiated with the object. Ordinary generic
  method bodies are instantiated on use. `StructSymbol` stores the hook
  names, defining name and field metadata. `has_lifecycle(type, true)`
  follows inline fields to classify owners and stops at pointers/references.
- `emit_struct_ctor` initializes fields in order before the outer hook.
  A nonempty literal evaluates each positional value once and invokes only
  the outer hook. A value from another owner transfers its existing state.
  `emit_struct_dtor` calls the outer hook and then fields in reverse order.
- The parser represents bare `move(x)` as `UnaryOp::Move`. A call such as
  `point.move(1)` remains a method call. There is no runtime move function.
- `check_assignable_value` rejects copying a move-only lvalue. A fresh struct
  literal or result can initialize storage directly. Named sources require
  `move(x)` for initialization, assignment, by-value arguments and returns.
  Only whole locals or by-value parameters can move. Self-moves, partial
  moves and move assignment to fields or array elements are errors.
- Semantic analysis keeps the existing initialization checks and tracks
  moved symbols by identity in `SemanticAnalyzer::moved`. Scope exit removes
  entries for that scope. A moved symbol cannot be read, borrowed, moved
  again or reinitialized. A new owner may move again. Generic inference
  reuses argument types so each move is checked once.
- `move_scope` limits transfers in branches, switches and loops to owners
  declared inside the path. Unconditional blocks can consume outer owners.
  Return expressions can consume any local owner of the current function.
  Their state changes are discarded before checking sibling paths.
- QuIR loads the source slot and marks its cleanup entry moved. There is no
  runtime ownership flag. `gen_expr_as` routes owning values to the destination.
  `gen_expr` registers unconsumed results and literals for cleanup after the
  full expression. Assignment evaluates the source, destroys the previous
  destination and installs the flattened slots. A move never reruns a hook.
- The existing `dtor_stack` tracks local slots, region boundaries, array
  snapshots and shutdown calls. `emit_dtors_to` walks back to lexical,
  break or continue marks. Return evaluates the result first, transfers
  into sret when needed, emits cleanup to zero, then restores compile-time
  ownership for sibling paths. Fallthrough skips already terminated blocks.
- Globals, pointers and references cannot move. A stored direct borrow
  pins the local. Passing its address directly to a function borrows
  through that expression. Aliases
  hidden behind raw pointers or calls are the programmer's responsibility.
  There is no general escape analysis. Process termination and fatal runtime
  errors bypass cleanup.

### dynamic

Top-level `dynamic` blocks contain global storage and exactly one defined
`void` hook of each kind with no parameters. Mutable globals require a
dynamic block. `attrs::find_entry` prefers `@entry` to `main`. During
global collection IRGen records lifecycle objects and hook pairs from loaded
modules in startup order. `gen_startup` initializes each block's objects,
calls `@onbegin` and stacks `@onend`. All normal entry exits destroy
locals first and unwind startup in reverse order. Each block's globals
remain live during its `@onend`. No trailing-return AST rewrite is needed.

---

### Lifecycle regression tests

Configure with `cmake -B build -DQUANT_ENABLE_TESTS=ON`, build, then run
`ctest --test-dir build --output-on-failure`. The existing Python runners
read `// expect: ...` (stdout tokens and a zero exit) and `// error: ...`
(required diagnostic substring for `_err.qu`) from the first five lines.
Run `python3 scripts/check_tests_aarch64.py` separately with QEMU.

## 13. Type Conversions

### Implicit widening only

No implicit narrowing. No implicit signed<->unsigned unless the target is strictly wider.

```
i8 a = 42;             // fits
i8 b = 300;            // ERROR: does not fit
i16 c = 30000;         // fits
i32 d = c;             // i16 -> i32: safe widening
```

Literals adapt to the target type when the value fits. Mixed-type binary expressions promote to a common type.

### as - value conversion

Numeric <-> numeric, or numeric -> string. Since `str` is `*char`, the latter
is a cast to a pointer and lowers to a call into the `std::format` runtime.

```
i64 a = 42 as i64;
i8 b = 1000 as i8;     // truncation (explicit only)
str s = 42 as str;     // number -> string
```

Only numeric types can be converted. Struct-to-struct or struct-to-int conversions are not allowed.

### as! - bit reinterpretation

Source and target must have the same size. No size check for pointer <-> pointer or reference <-> reference.

```
u32 x = -1 as i32 as! u32;
*i32 p = 0 as! *i32;
```

### Usual arithmetic conversions

Binary operations on mixed numeric types promote to a common type:
1. If either operand is `f64`, both become `f64`.
2. Otherwise if either is `f32`, both become `f32`.
3. For integer types: same signedness means larger wins; signed wins only if strictly larger.

### Comparison operators

Comparison operators work with mixed numeric types. Both operands are promoted to a common type, and the result is always `bool`. For non-numeric types, only `==` and `!=` are supported (and both sides must be the same type).

### Logical operators

`&&` and `||` require `bool` operands only. The unary `!` operator only works with `bool`. No implicit integer-to-bool conversion.

---

## 14. Standard Library

All stdlib is written in pure Quant. Key modules:

| Module        | Description                                    |
|---------------|------------------------------------------------|
| `std::io`     | `print`, `println`, `print_char`, `exit`, `readln` (owning `string`, strips `\n` / `\r\n`) |
| `std::format` | `as str` runtime: own heap buffer per result; decimal ints, fixed/scientific floats |
| `std::string` | String operations                              |
| `std::math`   | Math functions                                 |
| `std::heap`   | `heap_malloc`, `heap_realloc`, `heap_free`     |
| `std::arena`  | Bump allocator backed by mmap                  |
| `std::vector` | Generic `vec<T>` backed by heap                |
| `std::types`  | `option<T>`, `either<L,R>`, `pair<A,B>`, `slice<T>`, `result<T,E>` |

On Linux, I/O uses `@syscall`. On Windows, `@import` for WinAPI. On ZeroPoint (`std/zp/io/io.qu`), single-buffer syscalls: `print(str)`, `read(str)`, `open(str)` — the OS computes everything except the buffer. On SUPER OS (`std/superos/io/io.qu`), `int 0x80` syscalls: `print`, `println`, `print_char`, `read`, `write`, `mmap`, `munmap`, `sbrk`, `yield`, `getpid`, `exit`.

`option<T>` uses `@guard(has_value)` on the value field. `either<L,R>` uses guards on both variants.

`std::string` holds two things: `str_len`/`str_eq` over plain `str` (an alias
for `*char`), and the owning `string` type (`{data, len, cap}`) with `push`,
`push_str`, `get`, `cstr`, `sub`, `concat` and `free` on top of `std::heap`.

---

## 15. Compiler Architecture

### Pipeline

```
Source -> Lexer -> Parser -> AST -> Semantic Analysis -> IR -> IR Optimizer -> Native Backend -> ELF/PE32+
```

On Linux, the native backend links with `ld` (x86-64) or `ld.lld` (AArch64).

### Components

| Directory       | Purpose                                          |
|-----------------|--------------------------------------------------|
| `src/frontend/` | Lexer (`lexer.cpp`), Parser (`parser.cpp`), AST (`ast.cpp`) |
| `src/semantic/` | Semantic analysis, symbol table, type checking   |
| `src/ir/`       | IR generation (`ir_gen.cpp`), IR optimizer (`opt.cpp`) |
| `../qu-backend/` | Separate library: QUIR definitions, instruction selection (x86-64 `isel.cpp`, AArch64 `aarch64_isel.cpp`), emitters, ELF writer, PE writer |
| `src/modules/`  | Module loading                                   |
| `src/support/`  | Type context, symbol path utilities              |
| `src/utils/`    | Logger, error reporting, file manager            |
| `include/`      | All headers (mirrors `src/` structure)           |
| `std/`          | Standard library in Quant                        |

### Key files

- `src/semantic/semantic.cpp` (2852 lines) - the largest file; all type checking, attribute validation, generic instantiation.
- `src/ir/ir_gen.cpp` (2081 lines) - IR generation from AST.
- `include/quant/frontend/ast.h` - all AST node definitions.
- `qu-backend/include/qu-ir/ir.h` - all IR instruction definitions.
- `src/ir/opt.cpp` - target-independent IR optimizer (`-O0`..`-O3`): constant folding, constant/copy propagation through locals, CFG cleanup, compile-time evaluation of pure loops, dead code / dead store elimination, whole-program pruning. Temps are single-assignment; locals are mutable slots written only by `IRStoreLocal` (a local whose address is taken via `IRAddrOf` is never tracked).
- `include/quant/attributes/attributes.h` - attribute registry.
- `qu-backend/src/backend/aarch64_isel.cpp` (~950 lines) - AArch64 instruction selection and code generation.
- `qu-backend/src/backend/aarch_64.cpp` - AArch64 emitter (binary encoding for all instructions).

### IR

Register-based IR with labels. Key instructions: `IRLoadConst`, `IRBinary`, `IRCall`, `IRReturn`, `IRJump`, `IRBranch`, `IRGetField`, `IRSetField`, `IRCast`, `IRAlloca`, `IRRegionBegin`/`IRRegionAlloc`/`IRRegionEnd`, `IRLoadElement`, `IRStoreElement`.

### Data sections

`mc::Object` (qu-backend/include/backend/mc.h) carries two data buffers, not one:

- `data` — mutable globals (`gbl_N`), `.data` (`SHF_ALLOC | SHF_WRITE`).
- `rodata` — string literals (`str_N`), read-only (`SHF_ALLOC` on ELF, no `MEM_WRITE` on PE).

`Symbol::section` is an internal id: `SEC_TEXT = 0`, `SEC_DATA = 1`, `SEC_RODATA = 2`
— not an ELF section index. Both ISels write literals to `rodata` in
`emit_strings` and globals to `data` in `emit_globals`. All references to either
are PC-relative (`R_X86_64_PC32`, `ADRP`+`LO12_NC`), so the split changes no
instruction encoding and no relocation type. The writers translate the id into a
section index (`elf_section_of` in `elf_writer.cpp`, `symbol_rva` in
`pe_writer.cpp`). Nothing in codegen writes to a literal, so the read-only flag
is an invariant rather than an enforced check: `read(buf, n)` on a literal fails
with `-EFAULT` instead of corrupting neighbouring literals.

PE keeps four sections: `.text`, `.data`, `.rdata` (import descriptors, ILT, IAT,
DLL names — must stay writable for the IAT), `.rodata` (literals). `SizeOfHeaders`
is derived from the real header end (`0x80` DOS header + 4 + 20 + 240 + N*40,
rounded to `FILE_ALIGN`); the section headers must fit inside it.

### Struct return (sret)

The caller provides a hidden buffer pointer before user parameters, after
the receiver for a method. The callee writes the result there before cleanup
and returns zero. The caller consumes the result or schedules temporary
destruction. No second constructor runs at the destination.

### Multi-target support

`quant::codegen::Target` (`qu-backend/include/backend/target.h`) describes a target architecture and OS. Each target provides its ABI, syscall mapping, runtime and stdlib configuration, output format, and linker settings.

Currently supported targets:

* `x86_64-linux`
* `aarch64-linux`
* `x86_64-windows`
* `aarch64-zeropoint`
* `x86_64-superos`

`qu-backend`'s CMake builds only the targets selected by `QUANT_BACKENDS`. Unknown targets fail configuration, and the default host target must be enabled.

The compiler keeps target-specific logic inside the backend:

* instruction selection uses the appropriate calling convention: SysV, Win64, or AAPCS64;
* syscall numbers are mapped per target;
* runtime and stdlib behavior comes from the target;
* `link_spec()` controls linking and output settings;
* `static_stdlib_name()` controls prebuilt stdlib lookup.

`NativeBackend` dispatches code generation using the target's architecture and object format. Target-specific code does not leak into semantic analysis, module loading, or instruction selection.

`Options::target` and `CompilerContext::target` carry the resolved target configuration throughout compilation.

Use `scripts/check_target_baseline.py` to compare generated binaries and diagnostics before and after backend changes.

Adding a new target requires registering its name in `QUANT_BACKEND_KNOWN_TARGETS` (`qu-backend/CMakeLists.txt`) and adding a guarded factory declaration and a row in the explicit table in `qu-backend/src/backend/registry.cpp`. New architectures or object formats may also require extending the corresponding enums and generators.


### ZeroPoint target

ZeroPoint is an AArch64 ELF OS with its own minimal ABI ("Linux-like, different syscalls"):

- **Syscalls**: one `str buffer` argument in X0, number in X8, `SVC #0`. Numbers: write=0, read=1, open=10, exit=20. Everything except the buffer (length, descriptor, mode) is computed by the OS; `open` is read-only and returns nothing (the OS prints/stores the contents itself).
- **Output**: static-PIE (`ld.lld -pie --image-base=0x40000000`), ET_DYN, no interpreter; stock load address 0x40000000.
- **_start**: after `main` returns it parks the core (`WFE` + branch-to-self loop) because exit(20) is not implemented in the kernel yet. Compiler-emitted fatal exits use the same park loop; syscall 93 (Linux exit) is never used on this target.
- **Regions**: `region`/`alloc` are rejected at codegen time (no mmap/munmap in the ABI yet).
- **Heap**: the kernel has no malloc yet (MMU exists, allocation syscalls are TODO). Any `@syscall(N)` outside the ABI set is a compile-time error, so loading `std::heap`/`std::arena` fails cleanly instead of emitting undefined syscalls.
- **Format runtime**: `std::format` is not loaded on this target (`as str` casts fail at link time with undefined `qk_format_*`) until the kernel provides allocation.
- **Stdlib override**: `load "std::io"` resolves to `std/zp/io/io.qu` when the target is ZeroPoint (same pattern as the Windows `std/win/` override).

### SUPER OS target

[SUPER OS](https://github.com/grafmorkov/super-os) is an experimental x86-64 OS
with a ring-3 userland, written mostly in Quant. The `x86_64-superos` target emits
a non-PIE ELF64 `ET_EXEC` executable at base `0x400000` with the SysV AMD64 ABI;
user stack top is `0x600000`.

- **Syscalls**: `int 0x80`, number in RAX, six arguments in RDI/RSI/RDX/R10/R8/R9, result in RAX; negative results are errno values. Numbers are used as-is: read=0, write=1, mmap=9, munmap=11, sbrk=12, yield=24, getpid=39, exit=60. Other numbers fail semantic analysis via `validate_syscall()`.
- **Entry/exit**: `_start` calls `main`, then exits with syscall 60; `region`/`alloc` use `mmap`/`munmap`.
- **Stdlib override**: `load "std::io"` resolves to `std/superos/io/io.qu` (same `stdlib_root()` pattern as Windows and ZeroPoint). It provides `print`, `println`, `print_char`, `read`, `write`, `mmap`, `munmap`, `sbrk`, `yield`, `getpid` and `exit`.
- **Format runtime**: loaded — the OS has allocation, so `std::heap`, `std::arena` and `as str` work.
- **Smoke test**: `tests/superos_hello.qu`.

---

## 16. Compiler Invariants

1. **Struct layout is recursive.** Scalar fields take eight bytes. Inline structs occupy their full size.

2. **No implicit narrowing.** The semantic analyzer rejects any assignment where the source type cannot be widened to the target type.

3. **`bool` is not an integer.** No implicit conversion between `bool` and any integer type. `&&`/`||` require `bool` operands. `!` only works with `bool`. Using an integer where `bool` is expected is a compile error.

4. **Nullability is monotonically increasing.** Once a pointer variable is marked "maybe null", it can never lose that status. This prevents sound reference conversions.

5. **No implicit type inference.** Every variable must have an explicit type annotation. There is no `auto`, `let`, or `var` keyword.

6. **Function return type is mandatory.** Even for functions returning nothing, `void` must be specified.

7. **Immutable variables must be initialized.** Only `@init` or `mut` can bypass this check.

8. **Forward declarations are supported.** A function can be declared without a body, then defined later with the same signature.

9. **A destructible value has one owner.** A transfer must also suppress cleanup at the source.

10. **`for` loop `continue` executes the step.** The `for` loop is desugared at parse time into a `WhileStmt` that keeps its step expression in `for_step`; IR generation places the continue label right before the step. Plain `while` loops still jump straight to the condition (tests/for_continue.qu).

---

## 17. Common Mistakes / Wrong Assumptions

### DO NOT:

- **Keep ownership checks local.** References (`&T`) borrow storage. Quant has no general borrow checker or lifetime annotations.

- **Do not treat `&T` like C++ references.** Quant references are nullable-safe pointers. They are auto-dereferenced for field access but can be reassigned. They can be taken from pointers (with nullability checks).

- **Do not assume `bool` is interchangeable with integers.** `if (x)` where `x` is `i32` is a compile error. Use `if (x != 0)`.

- **Do not assume implicit narrowing is allowed.** `i8 b = 300;` is an error. Use explicit `as` casts.

- **Raw pointers do not own resources.** Put heap release in an owning struct destructor or use explicit heap functions.

- **Integer literals** support decimal, hex (`0x`), octal (`0o`) and binary (`0b`) forms, `_` digit separators, and explicit suffixes (`i8`..`u64`, with plain `u`/`U` as C-like `u32`). Unsuffixed values above `INT64_MAX` default to `u64`.

- **Do not use `#include`, `import`, `package`, or other module syntax from other languages.** Use `load "module::path";`.

- **Do not add `self.` prefix in method bodies.** Struct fields are accessed directly by name inside methods.

- **Do not assume operator overloading for structs.** `==`, `+`, etc. on struct values is not supported. Function and method overloading is supported.

- **Do not use integer types as array sizes in declarations.** Arrays are declared as pointers with `alloc`.

- **Do not invent language features.** There are no traits, interfaces, closures, lambdas, pattern matching, destructuring, optional chaining, null coalescing, or comprehensions.

- **Do not use `new` or `delete`.** Use `alloc` inside regions or `std::heap::heap_malloc`/`heap_free`.

- **Do not assume `char` is a separate type.** `char` is an alias for `u8`.

- **Do not use string interpolation or template literals.** Use `std::format` functions.

- **Do not assume default parameter values.** All function arguments must be provided.

- **Do not use semicolons after function definitions or struct definitions inside braces.** The semicolon goes after the closing brace of the struct: `struct X { ... };`

---

## 18. Canonical Examples

### Basic program

```
load "std::io";

@entry i32 main() {
    mut i32 x = 0;
    for (mut i32 i = 0; i < 10; i++) {
        x = x + i;
    }
    std::io::println(x as str);
    return 0;
}
```

### Region-based allocation

```
load "std::io";

i32 main() {
    region r {
        *i32 arr = alloc(i32, 5);
        for (mut i32 i = 0; i < 5; i++) {
            arr[i] = i * 10;
        }
        std::io::println(arr[2] as str);  // 20
    }
    return 0;
}
```

### Struct with methods

```
struct Counter {
    mut i32 val;

    void bump() {
        val = val + 1;
    }

    i32 get() {
        return val;
    }
};

i32 main() {
    Counter c = Counter{0};
    c.bump();
    c.bump();
    return c.get();  // 2
}
```

### References

```
struct Point {
    i32 x;
    i32 y;
};

void bump(mut &Point p) {
    p.x = p.x + 1;
}

i32 main() {
    mut Point p = {10, 20};
    bump(&p);
    return p.x;  // 11
}
```

### Generics

```
T identity<T>(T x) {
    return x;
}

i32 main() {
    i32 v = identity<i32>(42);
    return v;
}
```

### Nullability trap

```
i32 maybe_ref_error() {
    *i32 p = nullptr;
    p = alloc(i32, 1);
    &r = p;   // ERROR: p is still "maybe null"
    return 0;
}
```

### Option type (from stdlib)

```
load "std::types";
using std::types;
load "std::io";

i32 main() {
    option<i32> r = option_some<i32>(42);
    if (r.is_some()) {
        std::io::println(r.unwrap() as str);
    }
    return 0;
}
```

### Enum and switch

```
enum Color {
    Red,
    Green,
    Blue,
};

i32 main() {
    mut i32 c = Color::Red;
    switch (c) {
        case Color::Red: { return 1; }
        case Color::Green: { return 2; }
        case Color::Blue: { return 3; }
        default: { return 0; }
    }
}
```

### Pointer indexing

```
i32 main() {
    region r {
        *i32 buf = alloc(i32, 3);
        buf[0] = 10;
        buf[1] = 20;
        buf[2] = 30;
        return buf[1];  // 20
    }
}
```

---

## Conflicts and Documentation Issues

### 1. Struct field size

Use recursive inline sizes for field offsets, `sizeof`, typed allocation and copies.

### 2. `for` loop `continue` behavior

`continue` in a `for` loop executes the step expression before re-checking the condition (C semantics). The desugaring keeps the step in `WhileStmt::for_step`, and IR generation places the continue label before it (tests/for_continue.qu).

### 3. `switch` on `bool` type

docs/lang.md states "The switch expression must have type bool, char, or an integer type." The implementation (`semantic.cpp:1519-1522`) confirms this by checking `k >= TypeKind::Bool && k <= TypeKind::U64`.

### 4. Reference auto-dereferencing not documented as implicit

docs/lang.md shows reference field access working without explicit dereferencing, but does not explicitly state that `&T` auto-dereferences for ALL field access and indexing operations. The implementation (`semantic.cpp:566-568`, `semantic.cpp:2023-2025`) confirms this is a pervasive behavior.

### 5. Method implicit receiver calls

docs/lang.md does not document that methods can call sibling methods of the same struct without an explicit receiver. The implementation (`semantic.cpp:2558-2567`) confirms this implicit self-call behavior.

### 6. No `else if` as a separate construct

docs/lang.md shows `else if` syntax. The parser (`parser.cpp:586`) handles this by chaining `ElseIfStmt` nodes. It is not a separate statement type but part of the `if` AST node.

### 7. Bitcast (`as!`) allows pointer/reference conversions without size check

docs/lang.md says `as!` requires same-size types. Pointer and reference casts generally skip the size check. Owning struct values and raw storage casts to pointers to owners are restricted.

### 8. Number literals

The lexer (`lexer.cpp`) supports decimal, hex (`0x`), octal (`0o`) and binary
(`0b`) literals, `_` digit separators, and explicit integer suffixes
(`i8`..`u64`, plus plain `u`/`U` meaning `u32`). Unsuffixed values above
`INT64_MAX` are typed as `u64`.

### 9. String to numeric `as` conversion

docs/lang.md shows `str s = 42 as str;` and `str t = 3.14 as str;`. The implementation (`semantic.cpp:2926-2939`) confirms numeric-to-string conversion via `as` (`str` is `*char`, so this is the one value cast whose target is a pointer). However, string-to-numeric conversion is **not** supported - there is no `as` from `str` to any numeric type.

### 10. docs/lang.md mentions `else if` spacing inconsistency

docs/lang.md shows `else if(x == 10)` without a space, which may confuse formatting. Both `else if (` and `else if(` work since the parser simply looks for the `if` token after `else`.

### 11. Implicit `out` variable for struct-returning functions

The semantic analyzer (`semantic.cpp:1432-1446`) declares an implicit `out` variable for struct-returning functions. This is an internal compiler mechanism and not part of the language specification, but it affects how struct return values are handled internally.

### 12. docs/lang.md says `void main()` in examples

docs/lang.md shows `void main()` in the `using` example. However, the `@entry` attribute or a function named `main` with return type `i32` is the standard convention. `void main()` is valid but unusual.


## Explicit compile-time evaluation (`#`)

`#` marks an expression for AST interpretation during semantic analysis; its
result replaces that expression with a typed literal. It is not preprocessing.
The scalar evaluator keeps each call's locals isolated and resolves function
bodies in their defining namespace. A void call may be used as a statement,
but a top-level `#` expression must produce a supported scalar value.
Integer arithmetic follows the backend's 64-bit slots; signed division overflow
and invalid float-to-integer conversion produce compile-time diagnostics.
The existing step (50,000,000) and call-depth (128) limits remain in force.
Regression commands and measured performance are documented in `benchmark.md`.
