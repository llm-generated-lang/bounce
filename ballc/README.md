# ballc

`ballc` is the C bootstrap for BALL. It is a C11 interpreter and native code
generator for the same language as the Python reference. It is one C file,
uses only the C standard library and `libm`, and has no loops or branches in
the language it runs.

`ballc` exists to bootstrap `bounce` and Rill without Python. It can run
`bounce.rill`, and it can compile BALL source files to native x86-64 Linux
executables through the `native_runtime` template next to this directory.

## Build and run

From this directory, or with `make -C ballc` from the `bounce` repository:

```
make -C subprojects/compiler/ballc
subprojects/compiler/ballc/ballc examples/fizzbuzz.rill
subprojects/compiler/ballc/ballc -e '1 + 2 * 3'
make -C subprojects/compiler/ballc check
```

`ballc FILE.rill [ARGS...]` runs a file. Arguments after the file are passed
to the program through the builtin `args`. `ballc -e 'SOURCE' [ARGS...]` runs
source text. The program prints its final value and exits with status 0. A
syntax or runtime error prints a message with a line and column to standard
error and exits with status 1.

## Bootstrap bounce and Rill

From the BALL checkout root, with the `bounce` submodule checked out:

```
make -C subprojects/compiler/ballc
subprojects/compiler/ballc/ballc subprojects/compiler/bounce.rill \
  --native /tmp/bounce-stage1 subprojects/compiler/bounce.rill
/tmp/bounce-stage1 --native /tmp/bounce-stage2 subprojects/compiler/bounce.rill
cmp /tmp/bounce-stage1 /tmp/bounce-stage2

subprojects/compiler/ballc/ballc subprojects/compiler/bounce.rill \
  --native /tmp/rill subprojects/editor/rill.rill
```

The first command builds a native `bounce` from source with `ballc`. Stage 1
then compiles its own source to an identical stage 2 binary. The last command
builds the native Rill editor.

## banned.h

`banned.h` is copied unchanged from the Argo base and included in `ballc.c`
after all system headers. It turns functions such as `printf`, `sprintf`,
`memcpy`, `memset`, `strcpy`, `atoi`, `rand`, `getenv`-style mutators,
`setjmp`, and `system` into compile-time errors.

`ballc` uses `fputs`, `fputc`, and `snprintf` for output, explicit loops for
copies, arena allocation, and `strtod` for number parsing.

## What it supports

The full core language and standard library are present: `def`, `let`,
closures, currying, pipelines, numbers, strings, lists, records, dicts, all
operators, all core builtins, `empty_dict`, and the same rejection of loops,
branches, and recursion. Strings are UTF-8: `length`, `take`, `drop`, `first`,
`last`, `at`, `chars`, `ord`, and `reverse` use UTF-8 characters.

Source files support `?include`, `?include_path`, and `?governor` directives.
`-I DIR` and `--include-path DIR` add include search directories.
`--governor FILE` loads limits. The host builtins (`args`, `arch`, `io_*`,
`term_*`, `event_loop`) and C call bridges (`c_call_num`, `c_call_int`) are
present, including `io_mkdir` for creating output directories.

`ballc` also contains the x86-64 native backend. When run as the tree-walking
interpreter, it reads the `native_runtime` template next to the executable
(`../native_runtime` or `./native_runtime`) for `io_native_compile`.
`make native-runtime` rebuilds `../native_runtime`. Linked-library builds
(`io_link_runtime`, `--link`, `--cxx`) need the compiled native runtime; a
native `bounce` stage or the Python `ball` CLI handles them.

## Known limits

- `upper`, `lower`, and `trim` use the C locale byte functions.
- Numbers print with up to 15 significant digits (`%.15g`).
- `range` is capped at 10,000,000 items.
- `sort` and `sort_by` use stable insertion sort.
- There is no standard-input mode; use a file or `-e`.
- Native code generation is for x86-64 Linux only.

`check.sh` runs value checks, error checks, UTF-8 checks, include and governor
checks, the `banned.h` probe, and the examples when the BALL checkout is
present.

## Files

```
ballc.c    C11 lexer, parser, evaluator, standard library, native backend, and CLI
banned.h   unchanged header from the Argo base
Makefile   build, check, and native-runtime targets
check.sh   self-contained checks
tests/     golden output for the BALL examples
```
