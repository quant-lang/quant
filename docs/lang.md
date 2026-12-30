# Quant Language

## Types

| Type    | Size | Description        |
|---------|------|--------------------|
| void    | 0    | no value           |
| bool    | 1    | boolean            |
| i8      | 1    | signed byte        |
| i16     | 2    | signed short       |
| i32     | 4    | signed int         |
| i64     | 8    | signed long        |
| u8      | 1    | unsigned byte      |
| u16     | 2    | unsigned short     |
| u32     | 4    | unsigned int       |
| u64     | 8    | unsigned long      |
| f32     | 4    | float              |
| f64     | 8    | double             |
| str     | 8    | alias for `*char`  |
| char    | 1    | alias for `u8`     |
| *T      | 8    | pointer to T       |
| &T      | 8    | reference to T     |
| nullptr | 8    | "no pointer" value |

Integer literals are i32 by default. Float literals are f64 by default. Boolean literals `true` and `false` are `bool`.

Integer literals can be written in decimal, hex (`0x`/`0X`), binary (`0b`/`0B`) or
octal (`0o`/`0O`) form, and `_` can be used as a digit separator. An optional
type suffix (`i8`, `i16`, `i32`, `i64`, `u8`, `u16`, `u32`, `u64`) pins the
literal's type; the value must fit that type. A plain `u` or `U` is C-like
shorthand for `u32`. Unsuffixed literals above `INT64_MAX` default to `u64`.

```qu
u8  a = 0xFFu8;                      // 255, explicit u8
u32 b = 0xFFFFFFFFu;                 // C-like shorthand for u32
u64 c = 0xFFFF_FFFF_FFFF_FFFFu64;    // 18446744073709551615
u64 d = 0x8000_0000_0000_0000;       // unsuffixed, defaults to u64
i64 e = 0x7FFF_FFFF_FFFF_FFFF;       // 9223372036854775807
```

Float suffixes (`f32`/`f64`) and hex float literals (`0x1p3`) are not supported

`str` is not a type of its own: it is exactly `*char` (`char` is exactly `u8`), a
bare pointer to NUL-terminated bytes with no length and no capacity. The two
spellings are interchangeable, so a string literal fits any `*char` binding:

```qu
*char s = "10";     // literal, .rodata, read-only
str t = "hello";    // same type as *char
u8 c = s[0];        // str is a real pointer: it can be indexed
u64 n = sizeof(str);// 8
void print_len(*char p);   // a literal can be passed directly
```

## `nullptr`

`nullptr` means "there is no value to point to". You can only store it in a pointer variable:

```qu
*i32 p = nullptr;
```

You cannot use `nullptr` for references or other values.

Once a pointer may hold `nullptr`, the compiler treats it as "maybe null" forever, even if you put a real value into it later:

```qu
*i32 p = nullptr;

p = alloc(i32, 1); // p is still "maybe null"
```

This rule keeps things safe: a pointer that may be null cannot be turned into a reference. If you try, you get a compile error.

---

## Variables

```qu
i32 a = 10;            // immutable, must be initialized
mut str b = "hello";   // mutable
f64 c = 3.14;
f64 d = 1.5e2;         // scientific notation
```

Variables must have an explicit type annotation.

---

## Functions

```qu
i32 add(i32 x, i32 y) {
    return x + y;
}

void greet(str name) {
    std::io::print("hello ");
    std::io::print(name);
}

i32 main() {
    return 0;
}
```

- Return type is always required (use `void` if the function returns nothing).
- Parameters can be mutable: `void foo(mut i32 x)`.
- A non-void function must return on every path. A body that can fall through without a `return` is a compile error, even if another branch returns.

### Overloading

Same name, different parameter types or count:

```qu
i32 twice(i32 x) { return x * 2; }
f64 twice(f64 x) { return x * 2.0; }
i32 twice(i32 a, i32 b) { return a + b; }
```

Resolution: exact -> literals/widening -> pointer/reference. Ambiguous calls are errors. Return type alone is not enough. Forward declarations merge with definitions. Works for methods, `#` calls, generics.

---

## Control Flow

### if / else if / else

```qu
if (x < 10) {
    std::io::print("small");
}
else if(x == 10){
  std::io::print("medium");
}
else {
    std::io::print("big");
}
```

The `if` and `else if` conditions must be of type `bool` (a compile-time error otherwise).

### while

The `while` condition must be of type `bool`.

```qu
while (x > 0) {
    x--;
}
```

### for

`for` is a wrapper over `while`:

```qu
for (init; cond; step) {
    // body
}
```

is rewritten at parse time into:

```qu
{
    init;
    while (cond) {
        // body
        step;
    }
}
```

Examples:

```qu
for (mut i32 i = 0; i < 10; i++) {
    std::io::print(i as str);
}

// reuse an existing variable
for (i = 0; i < 10; i++) { ... }

// omitted clauses
for (;;) { ... }                 // infinite loop, use break
for (; i < 10; i++) { ... } // no init
```

Rules:

- `init` is either a variable declaration or an expression, both end with `;`. Since the loop counter is mutated by `step`, declare it with `mut` (unless the `step` only reads it).
- `cond` may be omitted (treated as `true`).
- `step` may be omitted.
- `continue` in a `for` loop runs the `step` before re-checking the condition (same as C).

### break / continue

`break` immediately exits the nearest enclosing `while` loop or `switch`.

`continue` skips the rest of the current loop iteration and starts the next one:

```qu
while (i < 10) {
    i = i + 1;

    if (i == 5) {
        break;      // stop the loop
    }

    if (i == 3) {
        continue;   // skip sum += i
    }

    sum = sum + i;
}
```

Notes:

- `break` can only be used inside a `while` loop or `switch`.
- `continue` can only be used inside a `while` loop.
- If a `switch` is inside a `while`, `break` leaves only the `switch`, while `continue` starts the next iteration of the enclosing loop.

### switch / case / default

`switch` selects one branch based on the value of an expression:

```qu
switch (x) {
    case 1: {
        std::io::print("one");
    }

    case 2: {
        std::io::print("two");
    }

    default: {
        std::io::print("other");
    }
}
```

Multiple `case` labels may share the same body, just like in C:

```qu
switch (x) {
    case 1:
    case 2: {
        std::io::print("one or two");
    }

    default: {
        std::io::print("other");
    }
}
```

Rules:

- The `switch` expression must have type `bool`, `char`, or an integer type.
- `case` values must be compile-time constants (literals, enum variants, or `const` variables).
- Duplicate `case` values are a compile-time error.
- `default` is optional. If no case matches and there is no `default`, execution simply continues after the `switch`.
- A `switch` is considered terminating only if every possible branch (`case` and `default`) terminates (for example, by `return`).

### References

References (`&T`) are another name for an existing variable. They take 8 bytes, like pointers.

Field access and indexing through a reference are automatically dereferenced:

```qu
struct Point { i32 x; i32 y; };

i32 main() {
    Point p = {10, 20};
    &Point r = &p;
    return r.x + r.y;   // field access through a reference
}
```

References can be reassigned to point to different variables (the reference itself must be `mut`):

```qu
struct Point { i32 x; i32 y; };

i32 main() {
    mut Point a = {10, 20};
    mut Point b = {1, 2};
    mut &Point r = &a;
    r = &b;             // reassign reference to point to b
    return r.x;         // 1
}
```

References can be passed to functions that accept reference parameters. To modify the referenced value, the parameter must be `mut`:

```qu
struct Point { i32 x; i32 y; };

void bump(mut &Point p) {
    p.x = p.x + 1;      // modifies the original variable
}

i32 main() {
    mut Point p = {10, 20};
    bump(&p);
    return p.x;         // 11
}
```

Note: a reference cannot be taken to a builtin value type (`i32`, `bool`, `f64`, ...).

---

## Operators

### Arithmetic

```text
+   -   *   /
```

### Comparison (result is `bool`)

```text
==   !=   <   <=   >   >=
```

### Bitwise

```text
&    (bitwise AND)
|    (bitwise OR)
```

`&` and `|` also accept two raw pointers of the same type. The pointers are
treated as plain addresses and the result keeps the pointer type.

### Logical (result is `bool`)

```text
&&   (and - both operands true -> true)
||   (or  - at least one true -> true)
```

### Compound Assignment

```text
+=   -=   *=   /=   &=   |=
```

Each desugars to `x = x op y` at parse time.

### Precedence (lowest -> highest)

```text
=   +=   -=   *=   /=   &=   |=
||
&&
|
&
==   !=
<   <=   >   >=
+   -
*   /
```

---

## Casts

### Value conversion (`as`)

Converts between numeric types. Also converts numbers to string (`str` is
`*char`, so this is a cast to a pointer).

```qu
i64 a = 42 as i64;       // i32 -> i64
i8  b = 1000 as i8;      // i32 -> i8  (truncation)
f64 c = 10 as f64;       // i32 -> f64
i32 d = 3.9 as i32;      // f64 -> i32 (truncates to 3)
str s = 42 as str;       // number -> string
str t = 3.14 as str;     // float -> string
```

`as str` writes each result into its own heap allocation. Integers are decimal.
Floats keep up to six fractional digits: fixed notation for magnitudes in
`[1e-4, 1e6)`, scientific notation outside it (`1.2345e20`), and `nan`/`inf`
for non-finite values.

### Implicit conversions (widening only)

Most numeric conversions happen automatically as long as they are guaranteed
to preserve the value. If a conversion could lose information, the compiler
rejects it and you must write an explicit as cast.

```qu
i8  a = 42;             // the literal fits in i8
u8  b = 200;            // the literal fits in u8
i16 c = 30000;          // the literal fits in i16
f32 d = 2.5;            // the literal becomes f32
i32 e = c;              // i16 -> i32 is a safe widening conversion
f64 f = a;              // i8 -> f64 is also safe
```

```qu
i8 g = 300;            // ERROR: 300 does not fit in i8
i8 h = 200;            // ERROR: literal out of range for i8
u8 i = -1;             // ERROR: negative values cannot be assigned to u8
```

The same rules apply when passing function arguments, returning values, or
initializing structs.

Integer literals in binary expressions adapt to the other operand whenever
possible. If both operands have different numeric types, they are promoted to
a common type before the operation.

```qu
i32 a = 5;
i64 b = 10;
i64 s = a + b;          // a is promoted to i64

f64 d = a * 1.5;        // a is promoted to f64

u8  r = 250 + 5;        // both literals fit in u8, result is u8 (255)
```

Comparison operators (==, !=, <, <=, >, >=) also work with mixed
numeric types. Both operands are converted to a common type before the
comparison, and the result is always bool.

Logical operators are stricter: && and || require bool operands, and the
unary ! operator only works with bool.

### Bit reinterpretation (`as!`)

Reinterprets the bytes of a value as a different type. Source and target must have the same size.

```qu
u32 x = -1 as i32 as! u32;   // reinterpret i32 bytes as u32
```

---

## Structs

```qu
struct Point {
    i32 x;
    i32 y;
};

i32 main() {
    Point p = { 10, 20 };
    return p.x + p.y;
}
````
An empty initializer zeroes fields recursively and ignores field defaults before constructors run.

```qu
Point zero = Point{};
Point same = {};
````

Implicit `{...}` also gets its type from a concrete context: a variable declaration, call argument, return, assignment or nested struct field. There is no general type inference for a bare `{}`:

```qu
use_point({1, 2});
return {1, 2};
mut Point p;
p = {};
Wrap w = {{1, 2}, 9};
````

`T{}` is the only initializer that allows the argument count to differ from the number of fields. Empty structs are allowed and occupy one 8-byte slot:

```
E e = E{};
```

Fields can be mutable:

```qu
struct Counter {
    mut i32 val;
};
```

Methods are also supported

```qu
struct Point {
    i32 x;
    i32 y;

    void set(i32 _x, i32 _y) {
        x = _x;
        y = _y;
    }
};
```

And generic methods

```qu
struct Box<T> {
    T value;

    void set(T v) {
        value = v;
    }

    T get() {
        return value;
    }
};
```

Methods get an implicit `this` pointer to the current struct. You can use a
field by its name (`x`) or write `this.x`. Use `this` when a parameter has the
same name as a field, or return it to chain method calls.

```qu
struct Point {
    mut i32 x;
    mut i32 y;

    // this.field disambiguates from a parameter of the same name
    void translate(i32 x) {
        this.x = this.x + x;
    }

    // returning this enables chaining: p.move(1, 2).move(3, 4)
    *Point move(i32 dx, i32 dy) {
        this.x = this.x + dx;
        this.y = this.y + dy;
        return this;
    }
};
```

---

### Object lifetime and ownership

A struct can define one `@ctor` and one `@dtor`. Both are `void` methods
without explicit arguments. The compiler calls them automatically:
`@ctor` runs after field initialization, and `@dtor` runs when the object
is destroyed.

```qu
load "std::heap";

struct Buffer {
    mut *void data;
    @ctor void open() { data = std::heap::heap_malloc(64); }
    @dtor void close() { std::heap::heap_free(data); }
}
```

Objects are destroyed automatically when they leave scope, in reverse
order. This also happens on normal `return`, `break` and `continue`.
Nested struct fields are initialized in declaration order and destroyed
in reverse order. Pointers and references do not own their targets.

`mut T value;` applies field defaults and zeroes the remaining fields.
`T{}` zeroes the fields and ignores their defaults. Constructors cannot
report failure, so check allocations yourself.

### Move

A struct is **move-only** if it has an `@dtor` or contains a move-only
field. A constructor alone does not make a struct move-only. Raw pointers
remain copyable and do not own the memory they point to.

Use `move(name)` to transfer a whole local variable or by-value parameter
to a new owner. The source becomes unusable and is not destroyed. The
constructor is not called again.

```qu
Buffer create() {
    mut Buffer b;
    return move(b);
}

void consume(Buffer b) {}

void main() {
    Buffer a = create();
    consume(move(a));
}
```

A move-only value cannot be copied. You can move it when initializing a
variable or field, passing it to a by-value parameter, returning it, or
assigning it to a whole mutable variable. Move assignment destroys the
old destination value first. Borrowing with a pointer or reference does
not transfer ownership.

Moves from fields, array elements, globals and borrowed objects are not
supported. Conditional moves of an outer variable are also not allowed.
There are no custom move methods, and `extern` functions cannot receive
or return owners by value.

Quant does not track arbitrary pointer aliases. Keep borrowed pointers
within the lifetime of their owner, and avoid pointers that depend on an
object staying at the same address. Destructors run on normal exits;
process termination, fatal errors and traps do not perform cleanup.

`std::string::string`, `std::vector::vec<T>` and `std::arena::Region`
manage their storage automatically. Their `free()` and `destroy()`
methods can still release it early. `str` remains a borrowed byte pointer.

## Enums

C-style enums with automatically assigned `i32` values starting from 0.

```qu
enum Color {
    Red,    // 0
    Green,  // 1
    Blue,   // 2
};
```

Variants are scoped to their enum and must be qualified:

```qu
i32 x = Color::Red;   // 0
i32 y = Color::Green; // 1
```

A bare variant name such as `Red` is a compile error.

Enums support attributes like `@public` and `@private`:

```qu
@public enum Status {
    Ok,
    Error,
};
```

---

## Generics

Structs can have type parameters with `<>`:

```qu
struct Box<T> {
    T value;
};
```

When you use a generic struct, pass the type argument in `<>`:

```qu
@init mut Box<i32> b;
b.value = 42;
```

Multiple type parameters are also supported:

```qu
struct Pair<A, B> {
    A first;
    B second;
};
```

Generics are compiled lazily: the concrete struct (like `Box$i32`) is created only when you first access a field.

### Generic Functions

Functions can also have type parameters:

```qu
T identity<T>(T x) {
    return x;
}
```

Pass the type argument when calling:

```qu
identity<i32>(42);
```

Multiple type parameters work too:

```qu
A swap<A, B>(A a, B b) {
    return a;
}
```

Generic functions are compiled separately for each type you actually use. For example, `identity<i32>` and `identity<bool>` become two independent functions.

---

## Modules

### Files and logical modules

A source unit is one file. Its optional `module` declaration names the logical
module that owns its declarations. A disk file without a declaration keeps
its path-derived namespace. A file can have at most one module declaration.

For example, these three files form one program.

```qu
// left.qu
module "a";
i32 first() { return second(); }
@private i32 twice(i32 x) { return x * 2; }
```

```qu
// right.qu
module "a";
i32 second() { return twice(21); }
```

```qu
// main.qu
load "right";
load "left";
i32 main() { return a::first(); }
```

Both files contribute to `a`. Either load order works. Their functions,
overloads, structs, enums, generic declarations and globals share the same
namespace. A matching ordinary function prototype can precede or follow
its definition. Two bodies for one signature, incompatible return types
and inconsistent visibility are errors. Generic functions require a
single declaration with a body for instantiation.

### Source selection

Compilation starts with the entry file and follows top-level `load`
statements. The target may also supply the formatting runtime. Declaring a
module does not load other files or its ancestors.

- `load "a::b";` looks for `a/b.qu` and direct `.qu` files in `a/b/` that
  declare `module "a::b";`. There is no recursive search. If the primary
  file declares a different module, the load selects only that file. Use
  its declared name to access its symbols. No alias is created.
- The first matching root wins. For `std::`, the target's embedded override
  precedes shared embedded sources, then the target's disk override.
  Ordinary disk lookup starts beside the file containing the load, then
  tries the entry directory, compiler root and working directory.
- Use `load "./part";` or `load "../util";` to select one file relative to
  the importing file. Omit the `.qu` suffix. Both slash styles work.
  Absolute paths are rejected. Named loads may not traverse outside the
  selected root through `..` or symlinks.
- Canonical disk paths and embedded source keys identify units. Repeated
  loads of one unit have no additional effect. A load between parts of
  one module adds the source without creating a dependency on itself.
  Cycles between distinct modules are errors at the closing load.

### Name lookup and initialization

After local declarations, unqualified lookup searches the current namespace
and its parents, then explicit imports. In `a::child::detail`, declarations
from `a::child` precede those from `a` when these modules are loaded. The
first scope containing the name supplies the entire overload set. A
private declaration or a failed overload match does not cause a retry in
another scope. Use a qualified path such as `a::first()` to select a
specific declaration. Parents and siblings do not implicitly import
children.

Visibility belongs to the declaring logical module. Its files share private
declarations. A child is a different module. `@hide` and `@unhide` set
defaults within a source file. Each new file starts public. Explicit
`@private` and `@public` take precedence.

Declarations are collected before function bodies. Startup follows the
dependency graph, visiting roots in name order and dependencies in load
order. Within a module, units are sorted by canonical key, then statements
run in source order. Global initializers and dynamic hooks run once.
Runtime initializers must only depend on values initialized earlier.
Lookup in a parent does not add a startup dependency. Shutdown runs in
reverse order on normal return from the entry function.

`extern` declares a function implemented outside of Quant (system calls, native runtime, or another module):

```qu
extern void print(str text);
```

Functions marked with `@syscall(N)` are lowered to a raw syscall with number N (remapped per target; on ZeroPoint and SUPER OS the number is used as the target's ABI number):

```qu
@syscall(1) extern i64 sys_write(i64 fd, str buf, i64 len);
```

The standard library (`std::io`, `std::heap`, `std::arena`, `std::string`, ...) is written in pure Quant: on Linux on top of syscalls, on Windows on top of `@import` (WinAPI), on ZeroPoint (`--target aarch64-zeropoint`) on top of single-buffer syscalls (`std/zp/io/io.qu`), and on SUPER OS (`--target x86_64-superos`) on top of `int 0x80` syscalls (`std/superos/io/io.qu`).

### `using`

Use `using` to make names from a loaded namespace available without a prefix.

```qu
load "std::io";
using std::io;

void main() {
    print("hello\n");   // instead of std::io::print
}
```

A module-level `using` applies across all parts of that module. A block-level
`using` applies from that statement to the end of the block. Imports refer
to the original symbols, including their overloads and visibility. After
direct declarations, inner imports take precedence over outer imports.
Within one scope the first import containing the name wins. Imports are
neither re-exported nor inherited by submodules.

---

## Attributes

Attributes annotate declarations with extra semantics. Syntax: `@name` before a declaration.

If the attribute takes arguments: `@name(expr1, expr2)`.

### Attribute lowering pass

Before semantic analysis, the compiler runs an attribute-lowering pass (`AttrEvaluator`) over each module AST. This pass rewrites supported runtime attributes into explicit code/initializers so later stages (semantic analysis, IR generation) can process them uniformly.

Currently the only runtime attribute handled by this pass is `@init`.

Supported attributes:

| Attribute  | Targets                              | Args | Description                                          |
|------------|--------------------------------------|------|------------------------------------------------------|
| `@entry`   | function                             | 0    | Mark function as program entry point                 |
| `@init`    | variable / field                     | 0    | Lower to explicit zero initialization and mark as initialized |
| `@guard`   | variable / field                      | 1    | Compile-time check: validate condition on use        |
| `@public`  | function / variable / field / struct | 0    | Make symbol visible outside the module               |
| `@private` | function / variable / field / struct | 0    | Hide symbol from other modules                       |
| `@hide`    | any top-level declaration            | 0    | Make all following declarations private by default   |
| `@unhide`  | any top-level declaration            | 0    | Reset @hide — following declarations are public      |
| `@syscall` | function (extern only)               | 1    | Lower function to raw syscall `N` (remapped per target) |
| `@export`  | function                             | 1    | Use `name` as the function symbol in the object file    |
| `@import`  | function (extern only)               | 1-2  | Import a function from a Windows DLL                    |
| `@ctor` | struct method | 0 | Run after field initialization |
| `@dtor` | struct method | 0 | Run before field destruction |
| `@onbegin` | function (inside `dynamic`)          | 0    | Called in the entry main at its start (see `dynamic`)   |
| `@onend`   | function (inside `dynamic`)          | 0    | Called on every normal entry exit (see `dynamic`) |

### `@entry`

The function with `@entry` is the program entry point (replaces `main` by name).

```qu
@entry i32 start() {
    return 0;
}
```

If no `@entry` is found, the linker falls back to a function named `main`.

### `@init`

Marks a variable or struct field without an explicit initializer as intentionally initialized.

During the attribute-lowering pass, `@init` is rewritten to an explicit zero initialization for types that can be represented by a zero value/cast:

```
@init T x;
```

becomes one of:

```
T x = false;     // bool
T x = 0 as T;    // value cast
T x = 0 as! T;   // bitcast
```

Cast kind selection is based on the target type/size:

- `bool` -> `false`
- pointer/reference -> `0 as! T`
- 4-byte scalar kinds (`i32`, `u32`, `f32`, `enum`) -> `0 as! T`
- 1/2/8-byte scalar kinds (`i8/u8/i16/u16/i64/u64/f64`, etc.) -> `0 as T`
- other representable sizes -> `0 as! T`

Examples:

```
@init i32 x;        // lowered to: i32 x = 0 as! i32;
@init i64 y;        // lowered to: i64 y = 0 as i64;
@init *i32 p;       // lowered to: *i32 p = 0 as! *i32;

struct Buf {
    @init i32 len;  // lowered to a zero default value for the field
};
```

If an explicit initializer (or struct field default value) is already present, the `@init` marker is removed.

For aggregate or generic types that cannot be expressed as a scalar zero-cast in the current IR, the declaration keeps `@init` semantics so it is still treated as initialized by semantic analysis (without forcing a cast lowering).

### `@guard`

Validates a condition at compile time when the value is used (passed to a function or when a struct field is accessed). If the condition evaluates to `false`, the compiler reports a `guard failed` error.

The guard condition must be a compile-time constant expression (literals, const variables, and comparisons between them).

```qu
i32 count = 1;
@guard(count > 0) mut i32 value;

value = 10;               // ok (writes are not guarded)

void work(i32 x) {}
work(value);              // passes: count > 0 is true at compile time
```

If the condition is false, compilation fails:

```qu
i32 count = 0;
@guard(count > 0) mut i32 value;

void work(i32 x) {}
work(value);              // error: guard failed for 'value' in call to 'work'
```

Guard also works on struct fields:

```qu
struct X {
    @guard(true) i32 data;
};
```

### `@private`

Restricts access to the declaring module. Other modules cannot call or reference the symbol. Works on functions, variables, struct fields, and struct methods.

```qu
@private i32 helper() {
    return 42;
}

struct Config {
    @private i32 secret;
    i32 value;

    @private void internal() { ... }
};

i32 public_fn() {
    return helper();     // ok - same module
}
```

Access from another module produces: `Cannot access private symbol` or `Cannot access private field`.

### `@public`

Explicitly marks a symbol as accessible from other modules. Works on functions, variables, struct fields, and struct methods. Useful inside `@hide` blocks.

### `@hide`

Makes following declarations private by default until `@unhide` or the end of the source file.

```qu
@hide i32 internal() { return 1; }
i32 also_internal()  { return 2; }   // private
@public i32 api()    { return 3; }   // public (explicit override)
i32 still_private()  { return 4; }   // private
@unhide i32 open()   { return 5; }   // public again
```

Works on struct fields and methods too:

```qu
@hide struct Config {
    i32 a;        // private
    i32 b;        // private
    @public i32 c; // public (explicit override)
};
```

### `@unhide`

Resets `@hide`. Following declarations are public by default.

```qu
@hide i32 a = 1;     // private
@unhide i32 b = 2;   // public
i32 c = 3;           // public
```

### `@syscall`

Declares an `extern` function implemented as a raw syscall. The argument is the syscall number. (Windows uses `@import` instead.)

```qu
@syscall(1) extern i64 sys_write(i64 fd, str buf, i64 len);
@syscall(60) extern void sys_exit(i64 code);
```

The generated wrapper follows the System V calling convention: arguments arrive in
`rdi, rsi, rdx, rcx, r8, r9` (up to 6), then `rcx` is moved to `r10`, the syscall
number is loaded into `rax`, and `syscall` is executed. The result is returned in `rax`.

On AArch64, source numbers follow the x86-64 convention and are remapped to Linux AArch64 at codegen time.
Arguments use `x0-x5`, the syscall number goes into `x8`, and `svc #0` is executed.

On the ZeroPoint target the number is used as-is (ZeroPoint ABI: write=0, read=1,
open=10, exit=20). ZeroPoint syscalls take a single `str buffer` argument in `x0`;
everything else (length, descriptor, mode) is computed by the OS.

```qu
// ZeroPoint ABI (std::zp::io / std/zp/io/io.qu)
@syscall(0)  extern void sys_print(str buffer);
@syscall(1)  extern void sys_read(str buffer);
@syscall(10) extern void sys_open(str buffer);   // read-only
```

SUPER OS (`--target x86_64-superos`) uses legacy `int 0x80` syscalls: the number
goes in `rax` and the six arguments in `rdi, rsi, rdx, r10, r8, r9`; the result
comes back in `rax`. Numbers are used as-is: read=0, write=1, mmap=9, munmap=11,
sbrk=12, yield=24, getpid=39, exit=60. Anything else is rejected at compile time.

```qu
// SUPER OS ABI (std/superos/io/io.qu)
@syscall(1)  extern i64 sys_write(i64 fd, str buf, i64 len);
@syscall(60) extern void sys_exit(i64 code);
```

```qu
extern void print(str text);   // error: @syscall requires extern
@syscall("1") extern i64 bad(); // error: argument must be an integer literal
```

### `@export`

Assigns a fixed symbol name to a function in the generated object file (instead of the
compiler-generated internal name `fn_<id>__<name>`). Useful for calling Quant functions
from native code or for stable symbols during debugging.

```qu
@export("my_func") i32 do_work() {
    return 42;
}
```

### `@import`

Declares an `extern` function implemented by a Windows DLL. The call is emitted
through the PE import table (IAT) by the native backend. Windows only.

The first argument is the DLL name. An optional second argument is the exported
symbol name; when omitted, the Quant function name is used as the export name.

```qu
@import("kernel32.dll", "ExitProcess") extern void sys_exit_process(u32 uExitCode);
@import("kernel32.dll") extern u32 GetTickCount();   // imports GetTickCount
```

On Linux, use `@syscall` instead.

```qu
@import extern i64 bad();          // error: @import requires a DLL name
extern i64 also_bad();             // error: @import requires extern
``` 
### `@onbegin` and `@onend`

Each hook must be a defined, non-generic `void` function without parameters.
The entry function runs the hooks for every loaded module, including libraries.

## `dynamic`

`dynamic { ... }` is a construct that declares global buffers and has construct and destruct functions. In dynamic constructions you can declare global variables (they become program globals), and the construct's functions are collected like regular functions.

A dynamic must be placed at the top level of a module. Dynamics inside other dynamics, inside namespaces or inside functions are compile errors.

Each dynamic must contain one `@onbegin` and one `@onend` function. Missing functions or multiple functions are compile errors.

The entry function is the one marked with `@entry`, or `main` by default.
Global lifecycle objects start in module and declaration order. Each dynamic
block initializes its objects before `@onbegin`. When the entry function
returns or falls through, its locals are destroyed first. Shutdown proceeds
in reverse startup order, so each `@onend` sees its own objects alive. A
module without a program entry has no independent startup or shutdown.

```qu
load "std::io";
using std::io;

dynamic {
    mut i32 counter = 0;

    @onbegin void init_counter() {
        counter = 42;
    }

    @onend void done_counter() {
        counter++;
    }
}

@entry i32 main() {
    println(counter as str); // prints 42
    return 0;
}
```

---

## Regions & Pointers. Arrays

A `region` owns the storage returned by `alloc`. All aliases become invalid when the region exits.

```qu
region r {
    *void p = alloc(32);
}
```

Use a typed allocation for an array.

```qu
region r {
    *i32 p = alloc(i32, 10);
    p[0] = 42;
    p[1] = p[0] + 1;
    std::io::print(p[0] as str);
    std::io::print_char(32 as i8);
    std::io::print(p[1] as str);
    std::io::print_char(10 as i8);
}
```

`alloc(size)` returns raw bytes as `*void`. `alloc(T, count)` returns `*T`.
Sizes and counts must be integers. For a type with lifecycle methods or
inline lifecycle fields, each typed element starts in increasing index order.
A zero count creates no elements. Replacing a live element destroys its old
value. Casting a raw buffer to a pointer to owners cannot start their lifetimes.

```qu
region r {
    *Buffer items = alloc(Buffer, 3);
    *Buffer alias = items;
}
```

The innermost region retains its arrays across nested blocks and iterations.
It destroys arrays in reverse allocation order and elements in reverse index
order, interleaved with its direct locals. Shorter-lived locals end at their
own scope exits. Storage is released last, including on early exits. The
1 MiB capacity includes alignment and a 32-byte record per nonempty
allocation of destructible elements. Raw heap buffers and arena `bump`
allocations do not construct elements. The raw-storage `std::vector` API
does not support elements requiring destruction.

---

## Buffers: `str` literals are read-only

`str` (`*char`) is a bare pointer with no length or capacity. String literals
live in `.rodata`, so `mut` does **not** make them writable:

```qu
mut str buf = "";
read(buf, 256); // -EFAULT
````

To get a writable buffer, allocate memory:

```qu
region r {
    *char buf = alloc(char, 256);
    i64 n = read(buf, 256);
}
```

Since `str` is `*char`, no cast is needed to pass a buffer to `read`. To get a
zero-filled, NUL-terminated buffer of a fixed size from an existing region, use
`std::arena::Region::buf`:

```qu
mut str buf = r.buf(256);
i64 n = read(buf, 256);
```

`buf(size)` returns `""` if the region is exhausted. Arena memory is released
at scope exit or earlier with `r.destroy()`. Use arenas for temporary/long-lived grouped allocations;
use `std::heap` for repeated allocations. No bounds checks are performed.

Nested regions are also supported:

```qu
region outer {
    *i32 a = alloc(i32, 1);
    region inner {
        *i32 b = alloc(i32, 1);
    }
}
```

---

## Comments

```qu
// line comment

/*
   block comment
*/
```

---

## `sizeof`

Compile-time type size query:

```qu
u64 sz = sizeof(i32);   // 4
u64 sz = sizeof(i64);   // 8
u64 sz = sizeof(u8);    // 1
u64 sz = sizeof(*T);    // 8  (pointer)
u64 sz = sizeof(&T);    // 8  (reference)
u64 sz = sizeof(str);   // 8  (str is *char, so a pointer size)
```

In generic functions, `sizeof(T)` substitutes the concrete type at compile time:

```qu
void foo<T>() {
   u64 x = sizeof(T);
}

void main() {
    foo<i64>();    // x = 8
    foo<i32>();    // x = 4
}
```

---

## Compile-Time Evaluation (`#`)

The `#` operator forces an expression to be evaluated at compile time. The result is replaced with a constant value, regardless of the optimization level

```qu
mut i32 a = #(2 + 3 * 4);   // 14, evaluated at compile time
mut i64 b = #factorial(10); // function call evaluated at compile time
mut bool c = #(10 > 3);     // true
```

`#` is explicit: unlike optimizer passes, it always performs the evaluation, even at `-O0`

### What can be evaluated

- Integer, float and bool literals, arithmetic and comparison operators.
- Logical operators with short-circuit `&&` / `||`.
- `sizeof` and numeric casts.
- Local variables with compile-time known values.
- Enum variants.
- Calls to defined, non-`extern` functions.
- `if` / `else`, `while` / `for`, `switch`, `break` and `continue`.
- Generic functions with concrete type arguments.

For example:

```qu
i32 factorial(i32 n) {
    mut i32 result = 1;

    while (n > 1) {
        result *= n;
        n -= 1;
    }

    return result;
}

i32 value = #factorial(10); // 3628800
```

### Restrictions

The compile-time evaluator currently does not support:

- Strings.
- Structs and arrays.
- Pointers and references.
- Field or index access.
- `extern` functions or syscalls.
- Runtime I/O.

If an expression cannot be evaluated at compile time, compilation fails:

```qu
mut i32 a = #(1 / 0);       // error: division by zero
mut i32 b = #(read_input()); // error: cannot evaluate at compile time
```

Evaluation has a step budget to prevent non-terminating compile-time code. If the budget is exceeded, the compiler reports:

```text
cannot evaluate expression at compile time
```

### Comptime Generics

`#` inside a generic function is evaluated when the generic is instantiated:

```qu
i32 size<T>() {
    return #(sizeof(T));
}

i32 a = size<i32>(); // 4
i32 b = size<i64>(); // 8
```

### `#` vs Optimization

`#` is a language feature, while optimization is optional compiler behavior.

```qu
i32 a = #(10 * 20); // guaranteed to be computed at compile time
i32 b = 10 * 20;   // may be folded by the optimizer
```

This means `#` can be used when compile-time evaluation is part of the program's intended behavior, not just an optimization opportunity.

### Casting the Result

`as` is postfix and binds tighter than `#`.

```qu
i32 value = #(2 + 2);
```

The result is computed during compilation. String conversion is currently not supported by the compile-time evaluator.

---

## How to Build and Run

```qu
qu file.qu -o output          # compile to native binary (ELF/PE32+)
qu file.qu --target aarch64   # cross-compile for AArch64 (ELF)
qu file.qu --target aarch64-zeropoint   # ZeroPoint OS (AArch64, static-PIE ELF)
qu file.qu --target x86_64-superos      # SUPER OS (x86-64, ELF64 ET_EXEC)
qu file.qu --emit-ir          # print intermediate representation
qu file.qu --time             # print compilation time
qu file.qu --no-compile       # semantic analysis only

qu file.qu -O2 -o output      # optimization level 0-3 (default: -O2)
```

### Self-hosting

Quant is also being rewritten in Quant as a self-hosted compiler. That implementation lives entirely in `src/self-hosted/` and is **completely separate from the C++ compiler**: the C++ build neither compiles nor invokes it, and it shares no code with the C++ frontend. It is a plain Quant program, built by the C++ compiler like any other `.qu` source:

```sh
qu src/self-hosted/main.qu -o out -O3
```

> [!NOTE]
> The self-hosted compiler is still in progress, and the code is not finished yet.

### Optimization levels

Quant performs optimization directly on its own IR, between IR generation and the native backend. This means the same optimizer is shared by every supported target: x86-64, AArch64, Windows, ZeroPoint and SUPER OS.

The goal is simple: **make the generated program smaller and faster without changing what it does.**

Optimization levels build on each other:

| Level | What happens                                                                                                                                             |
| ----- | -------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `-O0` | No optimization. The IR is passed to the backend almost as-is. Useful for debugging the compiler and inspecting raw IR.                                  |
| `-O1` | Cleans up the local mess: constant folding, algebraic simplification, constant/copy propagation, control-flow cleanup, dead temporaries and dead stores. |
| `-O2` | Everything from `-O1`, plus compile-time evaluation of pure loops and whole-program pruning of unused functions, strings and globals.                    |
| `-O3` | Same optimizations as `-O2`, but with an 8× larger budget for compile-time loop evaluation.                                                              |

For example, code that looks like this:

```qu
i32 x = 10 * 20;
i32 y = x + 5;
```

doesn't need to survive into the final machine code as a sequence of calculations. At `-O1`, the optimizer can reduce it to the equivalent of:

```qu
i32 y = 205;
```

Quant can also evaluate **pure loops at compile time**. A loop whose body only works with local variables and integer arithmetic can disappear entirely from runtime:

```qu
i32 sum = 0;

for (mut i32 i = 0; i < 100; i++) {
    sum += i;
}
```

At `-O2`, the compiler can calculate the result while compiling the program instead of making the generated executable perform the loop every time it runs. Nested loops, `if`/`switch`, `break` and `continue` are supported as long as the evaluated code remains within the allowed compile-time rules.

`-O3` does not introduce a completely different optimizer. It simply gives compile-time evaluation a much larger budget, allowing longer calculations to be folded before runtime.

Quant also removes things that the program never actually uses. At `-O2`, unused functions, string literals and globals are pruned from the IR. This is especially useful for the standard library, where a program may depend on a module without needing every symbol it contains.

Optimization is deliberately kept in the IR rather than being tied to a particular backend. The pipeline is therefore:

```text
Source
  ↓
Lexer → Parser → AST → Semantic
  ↓
IR generation
  ↓
IR optimization (-O0..-O3)
  ↓
Native backend
  ↓
ELF / PE32+
```

For debugging or experimentation, individual optimization passes can be disabled with `QUANT_SKIP`:

```text
QUANT_SKIP=fold,branch,locals,cfg,loop,dead,dse,prune
```

The available passes are:

- `fold` - constant folding and algebraic simplification
- `branch` - branch/jump simplification
- `locals` - constant and copy propagation through locals
- `cfg` - control-flow cleanup and unused-label removal
- `loop` - compile-time evaluation of pure loops
- `dead` - dead temporary elimination
- `dse` - dead-store elimination
- `prune` - unused function, string and global removal

Quant includes a small benchmark tool for observing what the optimizer actually does:

```text
build/bin/quant_bench file.qu
```

Example:

```md
### tests/bench_loop_fold.qu

Front end (lexer, parser, semantic, IR gen): 1.339 ms
Optimizer time is the minimum of 5 runs.

| level | optimize, ms | IR insts    | insts in 'main' | functions | loops folded | branches folded |
|-------|--------------|-------------|-----------------|-----------|--------------|-----------------|
| -O0   | 0.000        | 1442 (100%) | 150             | 38 / 38   | 0            | 0               |
| -O1   | 0.870        | 1107 (77%)  | 134             | 38 / 38   | 0            | 1               |
| -O2   | 10.0         | 636 (44%)   | 21              | 25 / 38   | 5            | 1               |
| -O3   | 9.997        | 636 (44%)   | 21              | 25 / 38   | 5            | 1               |
```

It reports optimizer time and resulting IR size for each optimization level.

Correctness is checked separately: `scripts/check_opt.py` runs the test suite against every optimization level and verifies that the observable program output remains identical to `-O0`.

The native backend generates machine code directly: x86-64 (ELF/PE32+) and AArch64 (ELF). No external assembler is required. Use `--target aarch64` (or `--target arm64`) to cross-compile for AArch64. Cross-linking uses `ld.lld` for AArch64 targets.

### Backend selection (CMake) vs target selection (--target)

The set of backends compiled into the compiler binary is fixed at CMake configure time
with `QUANT_BACKENDS`; `--target` then selects one of the enabled targets per compilation:

```shell
cmake -B build -DQUANT_BACKENDS="x86_64-linux;aarch64-linux;x86_64-windows;aarch64-zeropoint;x86_64-superos"
```

- Defaults to all known targets: `x86_64-linux;aarch64-linux;x86_64-windows;aarch64-zeropoint;x86_64-superos`.
- Only the enabled backends are compiled into the binary: an x86_64-only build contains no AArch64 code generator and no PE writer, a Windows-only build contains no ELF writer, and so on.
- Canonical target names: `x86_64-linux`, `aarch64-linux`, `x86_64-windows`, `aarch64-zeropoint`, `x86_64-superos`. Short aliases (`x86_64`, `arm64`, ...) are still accepted.
- An unknown target name fails with the list of known names; a known name that was not enabled in this build fails with the list of enabled backends and a reconfigure hint. There is no fallback to another backend.
- Without `--target`, the compiler uses its host's native backend (if enabled). For cross-compilation-oriented builds the default can be changed at CMake time: `-DQUANT_DEFAULT_TARGET=aarch64-zeropoint` or `-DQUANT_DEFAULT_TARGET=x86_64-superos` (must be one of `QUANT_BACKENDS`; validated at configure time).

ZeroPoint (`--target aarch64-zeropoint`) produces a position-independent static-PIE executable (`ld.lld -pie --image-base=0x40000000`): ET_DYN, no interpreter, stock load address 0x40000000. Syscalls follow the ZeroPoint ABI — a single `str buffer` in X0, number in X8, `SVC #0`; the OS computes everything else. All exits park on `WFE` (exit is not implemented in the kernel yet): after `main` returns, and in the compiler-emitted fatal paths too. The kernel has no malloc yet (MMU only), so `region`/`alloc`, `std::heap`, `std::arena` and the format runtime (`as str`) are unavailable; syscalls outside the ABI set are rejected at compile time.

SUPER OS (`--target x86_64-superos`) produces a non-PIE ELF64 `ET_EXEC` executable
loaded at `0x400000` (SysV AMD64 ABI, user stack top at `0x600000`). Syscalls go
through `int 0x80`: number in `rax`, arguments in `rdi, rsi, rdx, r10, r8, r9`,
result in `rax`, negative values are errno errors. The supported set is
read=0, write=1, mmap=9, munmap=11, sbrk=12, yield=24, getpid=39, exit=60; any
other `@syscall(N)` is a compile-time error. `load "std::io"` resolves to
`std/superos/io/io.qu`, which wraps those calls (`print`, `println`, `print_char`,
`read`, `write`, `mmap`, `munmap`, `sbrk`, `yield`, `getpid`, `exit`). Since the OS
provides allocation, `std::heap`, `std::arena` and the format runtime work here.
See [SUPER OS](https://github.com/grafmorkov/super-os) for the OS itself.

Requires: CMake 3.20+, C++20 compiler.

Per-platform builds live in dedicated toolchain files under `toolchains/`
(`linux-x86_64`, `linux-aarch64`, `windows-x86_64` via MinGW-w64).
`scripts/build_all.py` configures and builds each of them
(Ninja, Release, `-j$(nproc)`) into `build-<name>/bin/qu`; cross toolchains that
are not installed are skipped with a notice. The ZeroPoint compiler build uses
the same AArch64 Linux toolchain as the `aarch64` build (per the ZeroPoint
author's request); the `superos` build uses the Windows/MinGW-w64 toolchain and
enables `x86_64-superos` only.

---

## Notes

- String literals support escape sequences: `\n`, `\t`, `\r`, `\\`, `\"`, `\'`, `\0`.
- Character literals use single quotes: `'a'`, `'\n'`, etc. `char` is an alias for `u8`.
- Number literals support hex, binary and octal prefixes, `_` digit separators, and explicit integer type suffixes (see Number literals above).
