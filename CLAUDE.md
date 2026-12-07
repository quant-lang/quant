# CLAUDE.md

Quant is a compiler for a statically-typed systems language with C-like syntax.
The full language and architecture reference lives in `AI_CONTEXT.md` — read the
relevant section before working on a feature. This file holds the rules and the
project-specific knowledge that isn't obvious from reading a single file.

## Working rules

- Read the existing code before changing it. Keep changes small and scoped; no
  drive-by refactors.
- Compiler invariants (see `AI_CONTEXT.md` §16) are load-bearing. If a change
  needs to break one, say so explicitly and expect to update the docs and tests.
- Every behavior change needs a test. Tests ending in `_err.qu` must fail to
  compile and assert the error path; everything else must run.
- User-visible changes update `docs/lang.md`; semantics, architecture or
  invariant changes also update `AI_CONTEXT.md`.
- Do not import features from other languages without checking that they fit
  Quant's model (no GC, no RAII, explicit types, 8-byte struct fields).

### Do not hardcode line numbers

`AI_CONTEXT.md` has citations like `semantic.cpp:1519` that drift on nearly every
commit — several were already stale when this file was written. When editing it,
describe code by function or symbol name instead, and point at the file. If you
touch a section that contains line-number citations, convert them rather than
leaving them to rot. In `CLAUDE.md` itself, never add any.

## Toolchain

- C++20, CMake. The native backend (`qu-backend`: QUIR, instruction selection,
  ELF/PE writers) is a separate sibling repository; this repo only consumes it.
- Build directories already exist for each target (`build`, `build-windows`,
  `build-libqu`, `build-asan`, `build-aarch64`, ...). Reuse them instead of
  configuring new ones, and rebuild incrementally.
- Prefer `build-asan` for changes to lexer, parser or IR generation where
  memory bugs are the likely failure mode.
- Tests are plain `.qu` programs under `tests/`; `scripts/check_target_baseline.py`
  compares binaries and diagnostics across targets after backend changes.
- The standard library (`std/`) is Quant source. A change to a language feature
  that `std` relies on must be validated by compiling `std`, not just `tests/`.

## Change checklists

**Language feature:** implementation → tests (positive and `_err`) → `docs/lang.md`
→ `AI_CONTEXT.md` → verify multi-target builds and `scripts/check_target_baseline.py`.

**New target / ABI:** target implementation and factory in `qu-backend`, register
in `QUANT_BACKEND_KNOWN_TARGETS` and `registry.cpp`, add `std/<os>/` overrides only
where the OS really needs a different stdlib. See `CONTRIBUTING.md`.

## Editing style

Match the surrounding code: naming, brace style, comment density. Comments in
this codebase explain *why* a non-obvious choice was made, not what the line
does — keep that. When revising code, output only the changed portion unless
asked for the whole file.

## Git

Commit messages use a `area: summary` prefix (`core:`, `fix(ir):`, `docs:`).
Commit or push only when asked. If on `main`, branch first.

## Current work in progress

Struct **constructors and destructors** (`@ctor` / `@dtor`) are partially landed:
attributes are registered, the semantic rules exist (no args, `void`, non-extern,
non-generic, one per struct), and IR generation emits ctor calls on local
declaration plus dtor calls at scope exit, `return`, `break`, `continue`, and
region end, using a dtor stack with per-scope marks. There are tests under
`tests/struct_*ctor*` / `*dtor*`. Treat this as unfinished: check the current
state with `git log` and the tests before extending it, and expect the "No RAII,
no automatic destructors" claim in `AI_CONTEXT.md` §1 to need revising as the
feature completes.
