# bounce

bounce is the BALL compiler. It is written in BALL. It turns arithmetic
expressions into stack bytecode and x86-64 Linux machine code. It can compile
full BALL source files, link C and C++ libraries through BALL headers
(`.rillh`), and apply BALL governors (`.rillgov`).

bounce needs the BALL language runtime:
https://github.com/llm-generated-lang/ball

In a BALL checkout with submodules, this repository is at
`subprojects/compiler`.

## Run

From the BALL checkout root:

```
python3 ball subprojects/compiler/bounce.rill '1 + 2 * (3 - 5)'
python3 ball subprojects/compiler/bounce.rill --native prog '1 + 2 * (3 - 5)'
python3 ball subprojects/compiler/bounce.rill --native prog \
  --header subprojects/compiler/headers/math.rillh prog.rill
python3 ball subprojects/compiler/bounce.rill --native stage1 subprojects/compiler/bounce.rill
./stage1 '1 + 2 * 3'
```

## Files

- `bounce.rill`: compiler, bytecode VM, x86-64 backend, linker, and CLI
- `rillh.rill`: C header to BALL header translator
- `headers/`: BALL headers for libm and ncurses
- `governors/hardened.rillgov`: example governor
- `native_runtime`: prebuilt x86-64 Linux runtime template

Rebuild `native_runtime` from a BALL checkout with:

```
make -C bootstrap/c native-runtime
```

## License

MIT. See `LICENSE`.
