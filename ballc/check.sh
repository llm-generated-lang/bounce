#!/bin/sh
# Build-independent checks for ballc. Run from anywhere:
#   ./ballc/check.sh
#   make -C ballc check
set -u

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
examples_dir=""
if [ -d "$script_dir/../../../examples" ]; then
    examples_dir=$(CDPATH= cd -- "$script_dir/../../../examples" && pwd)
elif [ -n "${BALL_EXAMPLES:-}" ] && [ -d "$BALL_EXAMPLES" ]; then
    examples_dir=$BALL_EXAMPLES
fi
ballc="$script_dir/ballc"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
fail=0

if ! make -C "$script_dir" >/dev/null; then
    echo "FAIL: could not build ballc" >&2
    exit 1
fi

expect() {
    src=$1
    want=$2
    if ! got=$("$ballc" -e "$src" 2>"$work/last.err"); then
        echo "FAIL: error for: $src"
        sed -n '1,5p' "$work/last.err"
        fail=1
        return
    fi
    if [ "$got" != "$want" ]; then
        echo "FAIL: $src"
        echo "  expected: $want"
        echo "  got:      $got"
        fail=1
    fi
}

expect_err() {
    src=$1
    if "$ballc" -e "$src" >/dev/null 2>"$work/last.err"; then
        echo "FAIL: accepted forbidden or invalid source: $src"
        fail=1
    elif [ ! -s "$work/last.err" ]; then
        echo "FAIL: no error message for: $src"
        fail=1
    fi
}

# Core language and standard library.
expect '1 + 2 * 3' '7'
expect '10 / 4' '2.5'
expect '1 / 0' '0'
expect '1 < 2' '1'
expect '"a" ++ "b"' 'ab'
expect "[1] ++ [2, 3]" "[1, 2, 3]"
expect 'def add = fn(a, b) => a + b
def inc = add(1)
5 |> inc |> add(10)' '16'
expect 'def add3 = fn(a, b, c) => a + b + c
[add3(1, 2, 3), add3(1)(2)(3), add3(1, 2)(3), 1 |> add3(2, 3)]' '[6, 6, 6, 6]'
expect 'def make_adder = fn(n) => fn(x) => n + x
def add5 = make_adder(5)
add5(10)' '15'
expect 'let x = 1 in let x = x + 1 in x * 10' '20'
expect 'def x = 1
def x = x + 1
x' '2'
expect '3 |> fn(x) => x + 4' '7'
expect 'let f = fn(x) => x in [f == f, f == fn(x) => x]' '[1, 0]'
expect '[3, 4, 5, 6] |> keep(fn(n) => n % 2 == 0) |> map(fn(n) => n * n) |> foldl(fn(a, b) => a + b, 0)' '52'
expect '[2, 4, 6] |> all(fn(n) => n % 2 == 0)' '1'
expect '[2, 3, 4] |> any(fn(n) => n % 2 == 0)' '1'
expect '[] |> all(fn(n) => n)' '1'
expect '["a", "b", "c"] |> foldr(fn(x, acc) => "(" ++ x ++ acc ++ ")", "!")' '(a(b(c!)))'
expect 'range(5)' '[0, 1, 2, 3, 4]'
expect 'range(0)' '[]'
expect 'range(-3)' '[]'
expect 'range(3.9)' '[0, 1, 2]'
expect 'range(5) |> map(fn(n) => str(n * 2)) |> join(",")' '0,2,4,6,8'
expect '[10, 20, 30] |> take(2)' '[10, 20]'
expect '[10, 20, 30] |> drop(1)' '[20, 30]'
expect '[] |> first(99)' '99'
expect '[] |> last(99)' '99'
expect '[10, 20, 30] |> at(9, -1)' '-1'
expect '"hello" |> take(2)' 'he'
expect '"hello" |> drop(2)' 'llo'
expect '"hello" |> at(1, "x")' 'e'
expect '[[1, 2], [], [3]] |> flatten' '[1, 2, 3]'
expect '[3, 1, 2] |> sort |> reverse' '[3, 2, 1]'
expect '["b", "c", "a"] |> sort' '["a", "b", "c"]'
expect '[{name: "b", score: 2}, {name: "a", score: 3}, {name: "c", score: 1}] |> sort_by(fn(r) => r.score) |> map(fn(r) => r.name) |> join("")' 'cba'
expect '[{name: "x", key: 1}, {name: "y", key: 1}, {name: "z", key: 0}] |> sort_by(fn(r) => r.key) |> map(fn(r) => r.name) |> join("")' 'zxy'
expect '"  Hello World  " |> trim |> lower |> split(" ") |> map(upper) |> join("-")' 'HELLO-WORLD'
expect '"a,b,,c" |> split(",")' '["a", "b", "", "c"]'
expect '"abc" |> split("")' '["a", "b", "c"]'
expect '"abc" |> chars' '["a", "b", "c"]'
expect 'length("Привіт")' '6'
expect '"Привіт" |> take(2)' 'Пр'
expect '"Привіт" |> drop(2)' 'ивіт'
expect '"Привіт" |> at(1, "x")' 'р'
expect '"Привіт" |> chars |> take(2)' '["П", "р"]'
expect '"Привіт" |> reverse |> take(2)' 'ті'
expect '"Привіт" |> first("x")' 'П'
expect '"Привіт" |> last("x")' 'т'
expect 'ord("a")' '97'
expect 'ord("П")' '1055'
expect 'ord("你")' '20320'
expect_err 'ord("")'
expect 'num(" 12.5 ")' '12.5'
expect 'num("nope")' '0'
expect 'num("inf")' '0'
expect 'num("0x10")' '0'
expect 'str([1, "a"])' '[1, "a"]'
expect 'def r = {name: "tea", price: 4, stock: 2}
def p = r |> with({price: 5})
[r.price, p.price, p.stock, p.name]' '[4, 5, 2, "tea"]'
expect 'def bump = fn(d, w) => put(w, get(w, 0, d) + 1, d)
["a", "b", "a"] |> foldl(bump, empty_dict) |> items |> sort_by(fn(i) => -i.value) |> map(fn(i) => i.key ++ str(i.value)) |> join(",")' 'a2,b1'
expect 'let d = put("a", 1, empty_dict) in let e = put("b", 2, d) in [length(d), length(e), has("b", d), has("b", e)]' '[1, 2, 0, 1]'
expect 'put(2, "two", empty_dict) |> items' '[{key: 2, value: "two"}]'

# Loopless and branchless rules, and runtime errors.
expect_err 'if 1 then 2 else 3'
expect_err 'for x in [1]'
expect_err 'while 1'
expect_err 'match 1'
expect_err 'true'
expect_err '1 == 1 and 2 == 2'
expect_err '1 < 2 < 3'
expect_err 'fn() => 1'
expect_err 'f()'
expect_err 'let x = 1'
expect_err '1; 2'
expect_err '1 + "a"'
expect_err 'nope'
expect_err '1(2)'
expect_err '{a: 1}.b'
expect_err '[1, "a"] |> sort'
expect_err '1 |> map(fn(x) => x)'
expect_err 'range(10000001)'
expect_err 'def f = fn(x) => f(x)
f(1)'
expect_err 'let f = fn(x) => f(x) in f(1)'
expect_err 'let x = x in x'
expect_err 'def a = b
def b = 1
a'

# Includes are expanded before parsing.
mkdir -p "$work/incdir"
echo 'def twice = fn(x) => x * 2' > "$work/incdir/lib.rill"
printf '?include = [lib.rill]\ntwice(21)\n' > "$work/incdir/main.rill"
if ! got=$("$ballc" "$work/incdir/main.rill" 2>"$work/last.err") || [ "$got" != "42" ]; then
    echo "FAIL: ?include did not expand in the C bootstrap"
    fail=1
fi
mkdir -p "$work/searchdir" "$work/searchsrc"
echo 'def quad = fn(x) => x * 4' > "$work/searchdir/lib.rill"
printf '?include = [lib.rill]\nquad(10)\n' > "$work/searchsrc/cli.rill"
if ! got=$("$ballc" -I "$work/searchdir" "$work/searchsrc/cli.rill" 2>"$work/last.err") || [ "$got" != "40" ]; then
    echo "FAIL: -I did not add a search directory in the C bootstrap"
    fail=1
fi
printf '?include_path = [../searchdir]\n?include = [lib.rill]\nquad(11)\n' > "$work/searchsrc/infile.rill"
if ! got=$("$ballc" "$work/searchsrc/infile.rill" 2>"$work/last.err") || [ "$got" != "44" ]; then
    echo "FAIL: ?include_path did not expand in the C bootstrap"
    fail=1
fi

cat > "$work/limits.rillgov" <<'GOV'
# limits
?malloc_limit = 100
?thread_limit = 1
?hardened = 1
GOV
cat > "$work/govmain.rill" <<'GOV'
?governor = [limits.rillgov]
[gov_malloc(60), gov_malloc(50), gov_malloc(40),
 gov_thread_enter(1), gov_thread_enter(1), gov_thread_leave(1),
 gov_thread_enter(1), gov_hardened(1), gov_malloc_used(1)]
GOV
if ! got=$("$ballc" "$work/govmain.rill" 2>"$work/last.err") || [ "$got" != "[1, 0, 1, 1, 0, 1, 1, 1, 100]" ]; then
    echo "FAIL: ?governor did not expand in the C bootstrap"
    fail=1
fi
printf '[gov_malloc(60), gov_malloc(50), gov_thread_enter(1), gov_thread_enter(1), gov_malloc_limit(1)]\n' > "$work/govcli.rill"
if ! got=$("$ballc" --governor "$work/limits.rillgov" "$work/govcli.rill" 2>"$work/last.err") || [ "$got" != "[1, 0, 1, 0, 100]" ]; then
    echo "FAIL: --governor did not load limits in the C bootstrap"
    fail=1
fi

# Whole example programs when the BALL checkout is available.
if [ -n "$examples_dir" ]; then
    for name in fizzbuzz word_count sales; do
        if ! "$ballc" "$examples_dir/$name.rill" >"$work/$name.out" 2>"$work/$name.err"; then
            echo "FAIL: examples/$name.rill exited with an error"
            sed -n '1,5p' "$work/$name.err"
            fail=1
            continue
        fi
        if ! cmp -s "$script_dir/tests/$name.out" "$work/$name.out"; then
            echo "FAIL: examples/$name.rill output differs from the golden file"
            diff -u "$script_dir/tests/$name.out" "$work/$name.out" | sed -n '1,40p'
            fail=1
        fi
    done
fi

# banned.h must stay active: this probe must fail to compile.
probe_cc=${CC:-cc}
cat >"$work/probe.c" <<'EOF'
#include <stdio.h>
#include <string.h>
#include "banned.h"

int main(void)
{
    char buf[8];
    strcpy(buf, "x");
    printf("%s", buf);
    return 0;
}
EOF
if "$probe_cc" -std=c11 -I"$script_dir" -c "$work/probe.c" -o "$work/probe.o" >"$work/probe.log" 2>&1; then
    echo "FAIL: banned.h did not reject printf/strcpy"
    fail=1
fi

if [ "$fail" -eq 0 ]; then
    echo "C bootstrap checks passed."
fi
exit "$fail"
