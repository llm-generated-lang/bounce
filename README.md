# bounce

bounce is the BALL compiler. It is written in BALL. It turns arithmetic
expressions into stack bytecode and x86-64 Linux machine code. It can compile
full BALL source files, link C and C++ libraries through BALL headers
(`.rillh`), and apply BALL governors (`.rillgov`).

Part of [BALL](https://github.com/llm-generated-lang/ball), generated for
the [llm-generated-lang research record](https://github.com/llm-generated-lang).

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

## Bootstrap with ballc

`ballc` is the C bootstrap interpreter and native backend. It can run
`bounce.rill` and build a native `bounce` and Rill without Python:

```
make -C ballc
ballc/ballc bounce.rill --native /tmp/bounce-stage1 bounce.rill
/tmp/bounce-stage1 --native /tmp/bounce-stage2 bounce.rill
cmp /tmp/bounce-stage1 /tmp/bounce-stage2
ballc/ballc bounce.rill --native /tmp/rill ../editor/rill.rill
```

In a BALL checkout, `ballc` is at `subprojects/compiler/ballc`.

## Files

- `bounce.rill`: compiler, bytecode VM, x86-64 backend, linker, and CLI
- `ballc/`: C bootstrap interpreter and native runtime, used to bootstrap bounce and Rill
- `rillh.rill`: C header to BALL header translator
- `headers/`: BALL headers (`std.rillh` helpers, `math.rillh` for libm, `curses.rillh` for ncurses)
- `governors/bounce.rillgov`: resource governor for bounce and rillh
- `governors/hardened.rillgov`: example governor
- `native_runtime`: prebuilt x86-64 Linux runtime template

Rebuild `native_runtime` with:

```
make -C ballc native-runtime
```

## License

MIT. See `LICENSE`.
