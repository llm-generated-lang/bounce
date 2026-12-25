/*
 * ballc.c - the C bootstrap interpreter for BALL.
 *
 * BALL is loopless, branchless, and functional.  This bootstrap implements
 * the same core language and standard library as the Python reference in
 * the ball repository.  It can run bounce.rill and compile BALL programs to
 * native executables, so bounce and Rill can be bootstrapped without Python.
 *
 * banned.h is included after all system headers.  This file never calls a
 * function named in banned.h (no printf, memcpy, memset, strcpy, atoi, rand,
 * setjmp, and so on).  Memory for BALL values comes from an arena; the arena
 * is released as a whole when the process ends.
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef RILL_NATIVE_RUNTIME
extern char **environ;
#endif

#include "banned.h"

/* -------------------------------------------------------------------------
 * Arena and small helpers
 * ---------------------------------------------------------------------- */

typedef struct ArenaBlock {
    struct ArenaBlock *next;
    size_t used;
    size_t cap;
    unsigned char *data;
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
} Arena;

static void oom(void)
{
    fputs("ballc: out of memory\n", stderr);
    exit(2);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (p == NULL) {
        oom();
    }
    return p;
}

static void *xcalloc(size_t n, size_t size)
{
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (p == NULL) {
        oom();
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (q == NULL) {
        oom();
    }
    return q;
}

static void *arena_alloc(Arena *arena, size_t size)
{
    ArenaBlock *block;
    size_t cap;
    void *p;

    if (size == 0) {
        size = 1;
    }
    size = (size + 15u) & ~(size_t)15u;

    block = arena->head;
    if (block == NULL || size > block->cap - block->used) {
        cap = size > 65536u ? size : 65536u;
        block = xmalloc(sizeof(*block));
        block->data = xcalloc(1, cap);
        block->cap = cap;
        block->used = 0;
        block->next = arena->head;
        arena->head = block;
    }
    p = block->data + block->used;
    block->used += size;
    return p;
}

static void arena_free(Arena *arena)
{
    ArenaBlock *block = arena->head;
    while (block != NULL) {
        ArenaBlock *next = block->next;
        free(block->data);
        free(block);
        block = next;
    }
    arena->head = NULL;
}

static void arena_absorb(Arena *dst, Arena *src)
{
    ArenaBlock *block = src->head;
    while (block != NULL) {
        ArenaBlock *next = block->next;
        block->next = dst->head;
        dst->head = block;
        block = next;
    }
    src->head = NULL;
}

static int bytes_eq(const char *a, const char *b, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return 1;
}

static int text_eq(const char *text, size_t len, const char *literal)
{
    size_t n = strlen(literal);
    return len == n && bytes_eq(text, literal, n);
}

static int str_eq(const char *a, const char *b)
{
    size_t i = 0;
    while (a[i] != '\0' && a[i] == b[i]) {
        i++;
    }
    return a[i] == b[i];
}

static char *str_dup_n(Arena *arena, const char *s, size_t n)
{
    char *out = arena_alloc(arena, n + 1);
    size_t i;
    for (i = 0; i < n; i++) {
        out[i] = s[i];
    }
    out[n] = '\0';
    return out;
}

static int str_compare(const char *a, size_t alen, const char *b, size_t blen)
{
    size_t i = 0;
    while (i < alen && i < blen) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca != cb) {
            return ca < cb ? -1 : 1;
        }
        i++;
    }
    if (alen == blen) {
        return 0;
    }
    return alen < blen ? -1 : 1;
}

/* -------------------------------------------------------------------------
 * Types
 * ---------------------------------------------------------------------- */

typedef struct Value Value;
typedef struct Env Env;
typedef struct Node Node;
typedef struct VM VM;

typedef Value *(*BuiltinFn)(VM *vm, Value **args);

typedef enum {
    N_NUMBER,
    N_STRING,
    N_VAR,
    N_LIST,
    N_RECORD,
    N_FN,
    N_CALL,
    N_FIELD,
    N_UNARY,
    N_BINARY,
    N_LET
} NodeKind;

typedef enum {
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_MOD,
    OP_CONCAT,
    OP_EQ,
    OP_NE,
    OP_LT,
    OP_LE,
    OP_GT,
    OP_GE
} OpKind;

struct Node {
    NodeKind kind;
    int line;
    int col;
    union {
        double number;
        struct {
            const char *data;
            size_t len;
        } string;
        const char *name; /* N_VAR */
        struct {
            Node **items;
            size_t len;
        } list;
        struct {
            const char **names;
            Node **values;
            size_t len;
        } record;
        struct {
            const char **params;
            size_t nparams;
            Node *body;
        } fn;
        struct {
            Node *func;
            Node **args;
            size_t nargs;
        } call;
        struct {
            Node *obj;
            const char *name;
        } field;
        struct {
            Node *operand;
        } unary;
        struct {
            OpKind op;
            Node *left;
            Node *right;
        } binary;
        struct {
            const char *name;
            Node *value;
            Node *body;
        } let;
    } as;
};

typedef enum {
    VAL_NUMBER,
    VAL_STRING,
    VAL_LIST,
    VAL_RECORD,
    VAL_DICT,
    VAL_CLOSURE,
    VAL_BUILTIN,
    VAL_NATIVE_FN
} ValueKind;

typedef Value *(*NativeFn)(VM *vm, Env *env, Value *arg);

typedef struct {
    const char *name;
    Value *value;
} Field;

typedef struct {
    Value *key;   /* string or number */
    Value *value;
} DictEntry;

struct Value {
    ValueKind kind;
    union {
        double number;
        struct {
            char *chars;
            size_t len;
        } string;
        struct {
            Value **items;
            size_t len;
        } list;
        struct {
            Field *fields;
            size_t len;
        } record;
        struct {
            DictEntry *entries;
            size_t len;
        } dict;
        struct {
            const char **params;
            size_t nparams;
            Node *body;
            Env *env;
        } closure;
        struct {
            const char *name;
            size_t arity;
            BuiltinFn fn;
            Value **args;
            size_t nargs;
        } builtin;
        struct {
            NativeFn fn;
            Env *env;
        } native_fn;
    } as;
};

struct Env {
    Env *parent;
    const char *name;
    Value *value;
};

typedef struct {
    const char *name;
    Node *expr;
} Def;

typedef struct {
    Def *defs;
    size_t ndefs;
    Node *result;
} Program;

static unsigned long long rd_u64(const unsigned char *p);
static size_t elf_file_span(const unsigned char *elf, size_t len);
static size_t find_marker_bytes(const unsigned char *data, size_t len,
                                const char *marker, size_t mlen);

#if defined(__x86_64__)
#define RILL_ARCH "x86_64"
#elif defined(__aarch64__)
#define RILL_ARCH "aarch64"
#elif defined(__i386__)
#define RILL_ARCH "i386"
#else
#define RILL_ARCH "unknown"
#endif

struct VM {
    Arena arena;
    Env *globals;
    int failed;
    const char *phase;
    int line;
    int col;
    char msg[512];
    int argc;
    char **argv;
    int exit_code;
    int suppress_final;
    int in_parallel_worker;
    const char *source_path;
    char *include_dirs[64];
    int n_include_dirs;
    double gov_malloc_limit;
    double gov_malloc_used;
    double gov_thread_limit;
    double gov_thread_active;
    double gov_hardened;
};

static void vm_error(VM *vm, const char *phase, int line, int col,
                     const char *fmt, ...)
{
    va_list ap;
    if (vm->failed) {
        return;
    }
    vm->failed = 1;
    vm->phase = phase;
    vm->line = line;
    vm->col = col;
    va_start(ap, fmt);
    vsnprintf(vm->msg, sizeof(vm->msg), fmt, ap);
    va_end(ap);
}

static void attach_pos(VM *vm, int line, int col)
{
    if (vm->failed && vm->line == 0) {
        vm->line = line;
        vm->col = col;
    }
}

/* -------------------------------------------------------------------------
 * Lexer
 * ---------------------------------------------------------------------- */

typedef enum {
    T_NUMBER,
    T_STRING,
    T_IDENT,
    T_KEYWORD,
    T_SYMBOL,
    T_EOF
} TokKind;

typedef struct {
    TokKind kind;
    const char *start;
    size_t len;
    double number;
    const char *str; /* decoded string literal */
    size_t str_len;
    int line;
    int col;
} Token;

typedef struct {
    Token *items;
    size_t len;
    size_t cap;
} TokenVec;

static void token_push(TokenVec *tv, Token tok)
{
    if (tv->len == tv->cap) {
        size_t ncap = tv->cap ? tv->cap * 2 : 32;
        tv->items = xrealloc(tv->items, ncap * sizeof(*tv->items));
        tv->cap = ncap;
    }
    tv->items[tv->len++] = tok;
}

static const char *KEYWORD_LIST[] = {
    "def", "let", "in", "fn",
    "if", "then", "else",
    "for", "while", "loop",
    "match", "switch",
    "return", "true", "false",
    "and", "or", "include",
    NULL
};

static int is_keyword(const char *text, size_t len)
{
    size_t i;
    for (i = 0; KEYWORD_LIST[i] != NULL; i++) {
        if (text_eq(text, len, KEYWORD_LIST[i])) {
            return 1;
        }
    }
    return 0;
}

static const char *keyword_hint(const char *text, size_t len)
{
    if (text_eq(text, len, "if") || text_eq(text, len, "then") ||
        text_eq(text, len, "else")) {
        return "BALL is branchless: it has no if/then/else expression. Use arithmetic on 1/0 values or a bulk operation such as keep or map.";
    }
    if (text_eq(text, len, "for") || text_eq(text, len, "while") ||
        text_eq(text, len, "loop")) {
        return "BALL is loopless: it has no for/while/loop form. Use map, foldl, foldr, keep, or range.";
    }
    if (text_eq(text, len, "match") || text_eq(text, len, "switch")) {
        return "BALL is branchless: it has no match/switch expression. Use arithmetic on 1/0 values or a dict lookup.";
    }
    if (text_eq(text, len, "return")) {
        return "BALL has no return statement. A function body is one expression.";
    }
    if (text_eq(text, len, "true") || text_eq(text, len, "false")) {
        return "BALL has no boolean literals. Comparisons and predicates return 1 (yes) or 0 (no).";
    }
    if (text_eq(text, len, "and") || text_eq(text, len, "or")) {
        return "BALL has no boolean operators. Use * for and, and max(a, b) for or on 1/0 values.";
    }
    if (text_eq(text, len, "include")) {
        return "Includes are top-level directives: ?include = [file.rillh].";
    }
    return NULL;
}

static int is_ident_start(unsigned char ch)
{
    return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

static int is_ident_char(unsigned char ch)
{
    return is_ident_start(ch) || (ch >= '0' && ch <= '9');
}

static int is_two_char_symbol(char a, char b)
{
    return (a == '|' && b == '>') || (a == '=' && b == '>') ||
           (a == '=' && b == '=') || (a == '!' && b == '=') ||
           (a == '<' && b == '=') || (a == '>' && b == '=') ||
           (a == '+' && b == '+');
}

static TokenVec lex(VM *vm, const char *src)
{
    TokenVec tv = {NULL, 0, 0};
    size_t i = 0;
    size_t n = strlen(src);
    int line = 1;
    int col = 1;
    static const char *SINGLE = "+-*/%()[]{},:.=<>?";

    while (i < n) {
        unsigned char ch = (unsigned char)src[i];
        int sl;
        int sc;

        if (ch == '\n') {
            line++;
            col = 1;
            i++;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            i++;
            col++;
            continue;
        }
        if (ch == '#') {
            while (i < n && src[i] != '\n') {
                i++;
            }
            continue;
        }

        sl = line;
        sc = col;

        if (ch == '"') {
            char *buf = arena_alloc(&vm->arena, n - i + 1);
            size_t len = 0;
            int closed = 0;
            i++;
            col++;
            while (i < n) {
                char c = src[i];
                if (c == '\n') {
                    break;
                }
                if (c == '"') {
                    i++;
                    col++;
                    closed = 1;
                    break;
                }
                if (c == '\\') {
                    char esc;
                    char out;
                    if (i + 1 >= n) {
                        break;
                    }
                    esc = src[i + 1];
                    if (esc == 'n') {
                        out = '\n';
                    } else if (esc == 't') {
                        out = '\t';
                    } else if (esc == 'r') {
                        out = '\r';
                    } else if (esc == 'e') {
                        out = 27;
                    } else if (esc == '"') {
                        out = '"';
                    } else if (esc == '\\') {
                        out = '\\';
                    } else {
                        vm_error(vm, "syntax", line, col,
                                 "Unknown escape sequence '\\%c'. Use \\n, \\t, \\r, \\e, \\\" or \\\\.",
                                 esc);
                        free(tv.items);
                        tv.items = NULL;
                        return tv;
                    }
                    buf[len++] = out;
                    i += 2;
                    col += 2;
                } else {
                    buf[len++] = c;
                    i++;
                    col++;
                }
            }
            if (!closed) {
                vm_error(vm, "syntax", sl, sc,
                         "Unterminated string literal. Close it with a double quote.");
                free(tv.items);
                tv.items = NULL;
                return tv;
            }
            buf[len] = '\0';
            {
                Token tok;
                tok.kind = T_STRING;
                tok.start = NULL;
                tok.len = 0;
                tok.number = 0.0;
                tok.str = buf;
                tok.str_len = len;
                tok.line = sl;
                tok.col = sc;
                token_push(&tv, tok);
            }
            continue;
        }

        if (ch >= '0' && ch <= '9') {
            double num = 0.0;
            while (i < n && src[i] >= '0' && src[i] <= '9') {
                num = num * 10.0 + (double)(src[i] - '0');
                i++;
                col++;
            }
            if (i + 1 < n && src[i] == '.' && src[i + 1] >= '0' &&
                src[i + 1] <= '9') {
                double place = 0.1;
                i++;
                col++;
                while (i < n && src[i] >= '0' && src[i] <= '9') {
                    num += (double)(src[i] - '0') * place;
                    place *= 0.1;
                    i++;
                    col++;
                }
            }
            {
                Token tok;
                tok.kind = T_NUMBER;
                tok.start = NULL;
                tok.len = 0;
                tok.number = num;
                tok.str = NULL;
                tok.str_len = 0;
                tok.line = sl;
                tok.col = sc;
                token_push(&tv, tok);
            }
            continue;
        }

        if (is_ident_start(ch)) {
            size_t begin = i;
            TokKind kind;
            while (i < n && is_ident_char((unsigned char)src[i])) {
                i++;
                col++;
            }
            kind = is_keyword(src + begin, i - begin) ? T_KEYWORD : T_IDENT;
            {
                Token tok;
                tok.kind = kind;
                tok.start = src + begin;
                tok.len = i - begin;
                tok.number = 0.0;
                tok.str = NULL;
                tok.str_len = 0;
                tok.line = sl;
                tok.col = sc;
                token_push(&tv, tok);
            }
            continue;
        }

        if (i + 1 < n && is_two_char_symbol(src[i], src[i + 1])) {
            Token tok;
            tok.kind = T_SYMBOL;
            tok.start = src + i;
            tok.len = 2;
            tok.number = 0.0;
            tok.str = NULL;
            tok.str_len = 0;
            tok.line = sl;
            tok.col = sc;
            token_push(&tv, tok);
            i += 2;
            col += 2;
            continue;
        }

        if (ch != '\0' && strchr(SINGLE, (int)ch) != NULL) {
            Token tok;
            tok.kind = T_SYMBOL;
            tok.start = src + i;
            tok.len = 1;
            tok.number = 0.0;
            tok.str = NULL;
            tok.str_len = 0;
            tok.line = sl;
            tok.col = sc;
            token_push(&tv, tok);
            i++;
            col++;
            continue;
        }

        {
            const char *hint;
            if (ch == ';') {
                hint = "BALL has no statement separator. A program is zero or more defs plus one final expression.";
            } else if (ch == '&') {
                hint = "BALL has no boolean operators. Use * for and on 1/0 values.";
            } else if (ch == '|') {
                hint = "Use '|>' to pass a value into a function.";
            } else {
                hint = "Remove it, or write values as numbers, strings, lists, or records.";
            }
            vm_error(vm, "syntax", sl, sc, "Unexpected character '%c'. %s", ch,
                     hint);
            free(tv.items);
            tv.items = NULL;
            return tv;
        }
    }

    {
        Token eof;
        eof.kind = T_EOF;
        eof.start = NULL;
        eof.len = 0;
        eof.number = 0.0;
        eof.str = NULL;
        eof.str_len = 0;
        eof.line = line;
        eof.col = col;
        token_push(&tv, eof);
    }
    return tv;
}

/* -------------------------------------------------------------------------
 * Parser
 * ---------------------------------------------------------------------- */

typedef struct {
    VM *vm;
    Token *tokens;
    size_t len;
    size_t pos;
} Parser;

typedef struct {
    Node **items;
    size_t len;
    size_t cap;
} NodeVec;

typedef struct {
    const char **items;
    size_t len;
    size_t cap;
} NameVec;

typedef struct {
    Def *items;
    size_t len;
    size_t cap;
} DefVec;

static void nv_push(NodeVec *v, Node *n)
{
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, nc * sizeof(*v->items));
        v->cap = nc;
    }
    v->items[v->len++] = n;
}

static void namev_push(NameVec *v, const char *name)
{
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, nc * sizeof(*v->items));
        v->cap = nc;
    }
    v->items[v->len++] = name;
}

static void defv_push(DefVec *v, Def d)
{
    if (v->len == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 8;
        v->items = xrealloc(v->items, nc * sizeof(*v->items));
        v->cap = nc;
    }
    v->items[v->len++] = d;
}

static Node **nv_take(Arena *arena, NodeVec *v)
{
    Node **out = NULL;
    size_t i;
    if (v->len > 0) {
        out = arena_alloc(arena, v->len * sizeof(*out));
        for (i = 0; i < v->len; i++) {
            out[i] = v->items[i];
        }
    }
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
    return out;
}

static const char **namev_take(Arena *arena, NameVec *v)
{
    const char **out = NULL;
    size_t i;
    if (v->len > 0) {
        out = arena_alloc(arena, v->len * sizeof(*out));
        for (i = 0; i < v->len; i++) {
            out[i] = v->items[i];
        }
    }
    free(v->items);
    v->items = NULL;
    v->len = 0;
    v->cap = 0;
    return out;
}

static Token *p_peek(Parser *p)
{
    return &p->tokens[p->pos];
}

static Token *p_advance(Parser *p)
{
    Token *t = p_peek(p);
    if (t->kind != T_EOF) {
        p->pos++;
    }
    return t;
}

static int p_is(Parser *p, TokKind kind, const char *text)
{
    Token *t = p_peek(p);
    return t->kind == kind && text_eq(t->start, t->len, text);
}

static Token *p_take(Parser *p, TokKind kind, const char *text)
{
    if (p_is(p, kind, text)) {
        return p_advance(p);
    }
    return NULL;
}

static char *p_dup(Parser *p, const Token *t)
{
    return str_dup_n(&p->vm->arena, t->start, t->len);
}

static void p_keyword_error(Parser *p, const Token *t)
{
    const char *hint = keyword_hint(t->start, t->len);
    if (hint != NULL) {
        vm_error(p->vm, "syntax", t->line, t->col, "%s", hint);
    } else {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Unexpected keyword '%.*s' here.", (int)t->len, t->start);
    }
}

static Token *p_expect_symbol(Parser *p, const char *symbol)
{
    if (p_is(p, T_SYMBOL, symbol)) {
        return p_advance(p);
    }
    {
        Token *t = p_peek(p);
        if (t->kind == T_EOF) {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Expected '%s', found end of input.", symbol);
        } else if (t->kind == T_KEYWORD) {
            p_keyword_error(p, t);
        } else if (t->start != NULL) {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Expected '%s', found '%.*s'.", symbol, (int)t->len,
                     t->start);
        } else {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Expected '%s', found another token.", symbol);
        }
    }
    return NULL;
}

static Token *p_expect_ident(Parser *p, const char *what)
{
    Token *t = p_peek(p);
    if (t->kind == T_IDENT) {
        return p_advance(p);
    }
    if (t->kind == T_KEYWORD) {
        p_keyword_error(p, t);
        return NULL;
    }
    if (t->kind == T_EOF) {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Expected %s, found end of input.", what);
    } else {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Expected %s.", what);
    }
    return NULL;
}

static Node *node_new(Parser *p, NodeKind kind, int line, int col)
{
    Node *n = arena_alloc(&p->vm->arena, sizeof(*n));
    n->kind = kind;
    n->line = line;
    n->col = col;
    return n;
}

static Node *bin_new(Parser *p, OpKind op, Node *left, Node *right,
                     const Token *tok)
{
    Node *n = node_new(p, N_BINARY, tok->line, tok->col);
    n->as.binary.op = op;
    n->as.binary.left = left;
    n->as.binary.right = right;
    return n;
}

static Node *parse_expr(Parser *p);
static Node *parse_let(Parser *p);
static Node *parse_pipe(Parser *p);
static Node *parse_cmp(Parser *p);
static Node *parse_concat(Parser *p);
static Node *parse_add(Parser *p);
static Node *parse_mul(Parser *p);
static Node *parse_unary(Parser *p);
static Node *parse_postfix(Parser *p);
static Node *parse_primary(Parser *p);
static Node *parse_list(Parser *p);
static Node *parse_record(Parser *p);
static Node *parse_fn(Parser *p);
static Program *parse_program(Parser *p);

static int tok_starts_expression(const Token *t)
{
    if (t->kind == T_NUMBER || t->kind == T_STRING) {
        return 1;
    }
    if (t->kind == T_SYMBOL && t->len == 1 &&
        (t->start[0] == '(' || t->start[0] == '[' || t->start[0] == '{')) {
        return 1;
    }
    if (t->kind == T_KEYWORD && text_eq(t->start, t->len, "fn")) {
        return 1;
    }
    return 0;
}

static Program *parse_program(Parser *p)
{
    DefVec defs = {NULL, 0, 0};
    Program *prog;
    Token *t;
    Node *result;
    size_t i;

    if (p->vm->failed) {
        return NULL;
    }

    while (p_is(p, T_KEYWORD, "def")) {
        Token *def_tok = p_advance(p);
        Token *name_tok = p_expect_ident(p, "a name after 'def'");
        char *name;
        Node *expr;
        Def d;
        if (name_tok == NULL) {
            goto fail;
        }
        if (p_expect_symbol(p, "=") == NULL) {
            goto fail;
        }
        name = p_dup(p, name_tok);
        expr = parse_expr(p);
        if (expr == NULL) {
            goto fail;
        }
        d.name = name;
        d.expr = expr;
        (void)def_tok;
        defv_push(&defs, d);
    }

    t = p_peek(p);
    if (t->kind == T_EOF) {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Program is empty. Add a final expression.");
        goto fail;
    }

    result = parse_expr(p);
    if (result == NULL) {
        goto fail;
    }

    t = p_peek(p);
    if (t->kind != T_EOF) {
        if (t->kind == T_KEYWORD && !text_eq(t->start, t->len, "fn")) {
            if (text_eq(t->start, t->len, "def")) {
                vm_error(p->vm, "syntax", t->line, t->col,
                         "A 'def' must come before the final expression.");
            } else {
                p_keyword_error(p, t);
            }
            goto fail;
        }
        if (t->kind == T_IDENT) {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Unexpected name '%.*s' after the expression. Function calls need parentheses, as in f(x); a program has one final expression.",
                     (int)t->len, t->start);
            goto fail;
        }
        if (tok_starts_expression(t)) {
            if (t->kind == T_NUMBER) {
                vm_error(p->vm, "syntax", t->line, t->col,
                         "Unexpected number after the expression. Function calls need parentheses, as in f(x), and values need an operator between them.");
            } else if (t->kind == T_STRING) {
                vm_error(p->vm, "syntax", t->line, t->col,
                         "Unexpected a string after the expression. Function calls need parentheses, as in f(x), and values need an operator between them.");
            } else {
                vm_error(p->vm, "syntax", t->line, t->col,
                         "Unexpected '%.*s' after the expression. Function calls need parentheses, as in f(x), and values need an operator between them.",
                         (int)t->len, t->start);
            }
            goto fail;
        }
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Unexpected token after the expression. Combine values with an operator, or use 'def' for a top-level binding.");
        goto fail;
    }

    prog = arena_alloc(&p->vm->arena, sizeof(*prog));
    prog->ndefs = defs.len;
    prog->defs = NULL;
    if (defs.len > 0) {
        prog->defs = arena_alloc(&p->vm->arena, defs.len * sizeof(*prog->defs));
        for (i = 0; i < defs.len; i++) {
            prog->defs[i] = defs.items[i];
        }
    }
    prog->result = result;
    free(defs.items);
    return prog;

fail:
    free(defs.items);
    return NULL;
}

static Node *parse_expr(Parser *p)
{
    if (p_is(p, T_KEYWORD, "let")) {
        return parse_let(p);
    }
    return parse_pipe(p);
}

static Node *parse_let(Parser *p)
{
    Token *let_tok = p_advance(p);
    Token *name_tok = p_expect_ident(p, "a name after 'let'");
    Token *in_tok;
    Node *value;
    Node *body;
    Node *n;

    if (name_tok == NULL) {
        return NULL;
    }
    if (p_expect_symbol(p, "=") == NULL) {
        return NULL;
    }
    value = parse_expr(p);
    if (value == NULL) {
        return NULL;
    }
    if (!p_is(p, T_KEYWORD, "in")) {
        Token *t = p_peek(p);
        if (t->kind == T_EOF) {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Expected 'in' after the value of 'let %.*s'.",
                     (int)name_tok->len, name_tok->start);
        } else {
            vm_error(p->vm, "syntax", t->line, t->col,
                     "Expected 'in' after the value of 'let %.*s'.",
                     (int)name_tok->len, name_tok->start);
        }
        return NULL;
    }
    in_tok = p_advance(p);
    (void)in_tok;
    body = parse_expr(p);
    if (body == NULL) {
        return NULL;
    }
    n = node_new(p, N_LET, let_tok->line, let_tok->col);
    n->as.let.name = p_dup(p, name_tok);
    n->as.let.value = value;
    n->as.let.body = body;
    return n;
}

static Node *parse_pipe(Parser *p)
{
    Node *left = parse_cmp(p);
    if (left == NULL) {
        return NULL;
    }
    for (;;) {
        Token *op = p_take(p, T_SYMBOL, "|>");
        Node *right;
        Node **args;
        Node *call;
        if (op == NULL) {
            break;
        }
        right = parse_unary(p);
        if (right == NULL) {
            return NULL;
        }
        args = arena_alloc(&p->vm->arena, sizeof(*args));
        args[0] = left;
        call = node_new(p, N_CALL, op->line, op->col);
        call->as.call.func = right;
        call->as.call.args = args;
        call->as.call.nargs = 1;
        left = call;
    }
    return left;
}

static int cmp_op_for(const Token *t, OpKind *out)
{
    if (t->kind != T_SYMBOL) {
        return 0;
    }
    if (text_eq(t->start, t->len, "==")) {
        *out = OP_EQ;
    } else if (text_eq(t->start, t->len, "!=")) {
        *out = OP_NE;
    } else if (text_eq(t->start, t->len, "<")) {
        *out = OP_LT;
    } else if (text_eq(t->start, t->len, "<=")) {
        *out = OP_LE;
    } else if (text_eq(t->start, t->len, ">")) {
        *out = OP_GT;
    } else if (text_eq(t->start, t->len, ">=")) {
        *out = OP_GE;
    } else {
        return 0;
    }
    return 1;
}

static Node *parse_cmp(Parser *p)
{
    Node *left = parse_concat(p);
    OpKind op;
    Token *op_tok;
    Node *right;

    if (left == NULL) {
        return NULL;
    }
    if (!cmp_op_for(p_peek(p), &op)) {
        return left;
    }
    op_tok = p_advance(p);
    right = parse_concat(p);
    if (right == NULL) {
        return NULL;
    }
    left = bin_new(p, op, left, right, op_tok);
    if (cmp_op_for(p_peek(p), &op)) {
        Token *t = p_peek(p);
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Comparisons cannot be chained. Combine 1/0 results with * (and) or max (or).");
        return NULL;
    }
    return left;
}

static Node *parse_concat(Parser *p)
{
    Node *left = parse_add(p);
    if (left == NULL) {
        return NULL;
    }
    for (;;) {
        Token *op = p_take(p, T_SYMBOL, "++");
        Node *right;
        if (op == NULL) {
            break;
        }
        right = parse_add(p);
        if (right == NULL) {
            return NULL;
        }
        left = bin_new(p, OP_CONCAT, left, right, op);
    }
    return left;
}

static Node *parse_add(Parser *p)
{
    Node *left = parse_mul(p);
    if (left == NULL) {
        return NULL;
    }
    for (;;) {
        Token *t = p_peek(p);
        Token *op;
        Node *right;
        OpKind kind;
        if (p_is(p, T_SYMBOL, "+")) {
            kind = OP_ADD;
        } else if (p_is(p, T_SYMBOL, "-")) {
            kind = OP_SUB;
        } else {
            break;
        }
        op = p_advance(p);
        right = parse_mul(p);
        if (right == NULL) {
            return NULL;
        }
        (void)t;
        left = bin_new(p, kind, left, right, op);
    }
    return left;
}

static Node *parse_mul(Parser *p)
{
    Node *left = parse_unary(p);
    if (left == NULL) {
        return NULL;
    }
    for (;;) {
        Token *op;
        Node *right;
        OpKind kind;
        if (p_is(p, T_SYMBOL, "*")) {
            kind = OP_MUL;
        } else if (p_is(p, T_SYMBOL, "/")) {
            kind = OP_DIV;
        } else if (p_is(p, T_SYMBOL, "%")) {
            kind = OP_MOD;
        } else {
            break;
        }
        op = p_advance(p);
        right = parse_unary(p);
        if (right == NULL) {
            return NULL;
        }
        left = bin_new(p, kind, left, right, op);
    }
    return left;
}

static Node *parse_unary(Parser *p)
{
    Token *minus = p_take(p, T_SYMBOL, "-");
    if (minus != NULL) {
        Node *operand = parse_unary(p);
        Node *n;
        if (operand == NULL) {
            return NULL;
        }
        n = node_new(p, N_UNARY, minus->line, minus->col);
        n->as.unary.operand = operand;
        return n;
    }
    return parse_postfix(p);
}

static Node **parse_args(Parser *p, const Token *open, size_t *out_len)
{
    NodeVec args = {NULL, 0, 0};
    Node *arg;
    Node **out;

    if (p_is(p, T_SYMBOL, ")")) {
        vm_error(p->vm, "syntax", open->line, open->col,
                 "Empty argument lists are not allowed. A BALL function needs at least one argument.");
        return NULL;
    }
    for (;;) {
        arg = parse_expr(p);
        if (arg == NULL) {
            free(args.items);
            return NULL;
        }
        nv_push(&args, arg);
        if (p_take(p, T_SYMBOL, ",") != NULL) {
            if (p_is(p, T_SYMBOL, ")")) {
                break;
            }
            continue;
        }
        break;
    }
    if (p_expect_symbol(p, ")") == NULL) {
        free(args.items);
        return NULL;
    }
    *out_len = args.len;
    out = nv_take(&p->vm->arena, &args);
    return out;
}

static Node *parse_postfix(Parser *p)
{
    Node *expr = parse_primary(p);
    if (expr == NULL) {
        return NULL;
    }
    for (;;) {
        if (p_is(p, T_SYMBOL, ".")) {
            Token *dot = p_advance(p);
            Token *name = p_expect_ident(p, "a field name after '.'");
            Node *field;
            if (name == NULL) {
                return NULL;
            }
            field = node_new(p, N_FIELD, dot->line, dot->col);
            field->as.field.obj = expr;
            field->as.field.name = p_dup(p, name);
            expr = field;
        } else if (p_is(p, T_SYMBOL, "(")) {
            Token *open = p_advance(p);
            Node **args = NULL;
            size_t nargs = 0;
            Node *call;
            args = parse_args(p, open, &nargs);
            if (p->vm->failed) {
                return NULL;
            }
            call = node_new(p, N_CALL, open->line, open->col);
            call->as.call.func = expr;
            call->as.call.args = args;
            call->as.call.nargs = nargs;
            expr = call;
        } else {
            break;
        }
    }
    return expr;
}

static Node *parse_primary(Parser *p)
{
    Token *t = p_peek(p);

    if (t->kind == T_NUMBER) {
        Node *n;
        p_advance(p);
        n = node_new(p, N_NUMBER, t->line, t->col);
        n->as.number = t->number;
        return n;
    }

    if (t->kind == T_STRING) {
        Node *n;
        p_advance(p);
        n = node_new(p, N_STRING, t->line, t->col);
        n->as.string.data = t->str;
        n->as.string.len = t->str_len;
        return n;
    }

    if (t->kind == T_IDENT) {
        Node *n;
        p_advance(p);
        n = node_new(p, N_VAR, t->line, t->col);
        n->as.name = p_dup(p, t);
        return n;
    }

    if (t->kind == T_KEYWORD) {
        if (text_eq(t->start, t->len, "fn")) {
            return parse_fn(p);
        }
        p_keyword_error(p, t);
        return NULL;
    }

    if (p_take(p, T_SYMBOL, "(") != NULL) {
        Node *inner = parse_expr(p);
        if (inner == NULL) {
            return NULL;
        }
        if (p_expect_symbol(p, ")") == NULL) {
            return NULL;
        }
        return inner;
    }

    if (t->kind == T_SYMBOL && text_eq(t->start, t->len, "[")) {
        return parse_list(p);
    }

    if (t->kind == T_SYMBOL && text_eq(t->start, t->len, "{")) {
        return parse_record(p);
    }

    if (t->kind == T_EOF) {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Unexpected end of input. An expression is missing.");
        return NULL;
    }

    if (t->start != NULL) {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Unexpected '%.*s'. An expression was expected.",
                 (int)t->len, t->start);
    } else {
        vm_error(p->vm, "syntax", t->line, t->col,
                 "Unexpected token. An expression was expected.");
    }
    return NULL;
}

static Node *parse_list(Parser *p)
{
    Token *open = p_advance(p); /* '[' */
    NodeVec items = {NULL, 0, 0};
    Node *n;
    Node **taken;

    if (!p_is(p, T_SYMBOL, "]")) {
        for (;;) {
            Node *item = parse_expr(p);
            if (item == NULL) {
                free(items.items);
                return NULL;
            }
            nv_push(&items, item);
            if (p_take(p, T_SYMBOL, ",") != NULL) {
                if (p_is(p, T_SYMBOL, "]")) {
                    break;
                }
                continue;
            }
            break;
        }
    }
    if (p_expect_symbol(p, "]") == NULL) {
        free(items.items);
        return NULL;
    }
    n = node_new(p, N_LIST, open->line, open->col);
    n->as.list.len = items.len;
    taken = nv_take(&p->vm->arena, &items);
    n->as.list.items = taken;
    return n;
}

static Node *parse_record(Parser *p)
{
    Token *open = p_advance(p); /* '{' */
    NameVec names = {NULL, 0, 0};
    NodeVec values = {NULL, 0, 0};
    Node *n;
    size_t i;

    if (!p_is(p, T_SYMBOL, "}")) {
        for (;;) {
            Token *key = p_expect_ident(p, "a field name before ':'");
            Node *value;
            char *name_copy;
            if (key == NULL) {
                goto fail;
            }
            for (i = 0; i < names.len; i++) {
                if (text_eq(key->start, key->len, names.items[i])) {
                    vm_error(p->vm, "syntax", key->line, key->col,
                             "Record field '%.*s' is given more than once.",
                             (int)key->len, key->start);
                    goto fail;
                }
            }
            if (p_expect_symbol(p, ":") == NULL) {
                goto fail;
            }
            value = parse_expr(p);
            if (value == NULL) {
                goto fail;
            }
            name_copy = p_dup(p, key);
            namev_push(&names, name_copy);
            nv_push(&values, value);
            if (p_take(p, T_SYMBOL, ",") != NULL) {
                if (p_is(p, T_SYMBOL, "}")) {
                    break;
                }
                continue;
            }
            break;
        }
    }
    if (p_expect_symbol(p, "}") == NULL) {
        goto fail;
    }
    n = node_new(p, N_RECORD, open->line, open->col);
    n->as.record.len = names.len;
    n->as.record.names = namev_take(&p->vm->arena, &names);
    n->as.record.values = nv_take(&p->vm->arena, &values);
    return n;

fail:
    free(names.items);
    free(values.items);
    return NULL;
}

static Node *parse_fn(Parser *p)
{
    Token *kw = p_advance(p); /* 'fn' */
    NameVec params = {NULL, 0, 0};
    Node *body;
    Node *n;
    size_t i;

    if (p_expect_symbol(p, "(") == NULL) {
        goto fail;
    }
    if (p_is(p, T_SYMBOL, ")")) {
        vm_error(p->vm, "syntax", kw->line, kw->col,
                 "A function needs at least one parameter.");
        goto fail;
    }
    for (;;) {
        Token *param = p_expect_ident(p, "a parameter name");
        char *copy;
        if (param == NULL) {
            goto fail;
        }
        for (i = 0; i < params.len; i++) {
            if (text_eq(param->start, param->len, params.items[i])) {
                vm_error(p->vm, "syntax", param->line, param->col,
                         "Parameter '%.*s' is given more than once.",
                         (int)param->len, param->start);
                goto fail;
            }
        }
        copy = p_dup(p, param);
        namev_push(&params, copy);
        if (p_take(p, T_SYMBOL, ",") != NULL) {
            if (p_is(p, T_SYMBOL, ")")) {
                break;
            }
            continue;
        }
        break;
    }
    if (p_expect_symbol(p, ")") == NULL) {
        goto fail;
    }
    if (p_expect_symbol(p, "=>") == NULL) {
        goto fail;
    }
    body = parse_expr(p);
    if (body == NULL) {
        goto fail;
    }
    n = node_new(p, N_FN, kw->line, kw->col);
    n->as.fn.nparams = params.len;
    n->as.fn.params = namev_take(&p->vm->arena, &params);
    n->as.fn.body = body;
    return n;

fail:
    free(params.items);
    return NULL;
}

/* -------------------------------------------------------------------------
 * Values and helpers
 * ---------------------------------------------------------------------- */

#define NO_INDEX ((size_t)-1)

static Value *val_new(VM *vm, ValueKind kind)
{
    Value *v = arena_alloc(&vm->arena, sizeof(*v));
    v->kind = kind;
    return v;
}

static Value *make_number(VM *vm, double n)
{
    Value *v = val_new(vm, VAL_NUMBER);
    v->as.number = n;
    return v;
}

static Value *make_string(VM *vm, const char *s, size_t len)
{
    Value *v = val_new(vm, VAL_STRING);
    v->as.string.chars = str_dup_n(&vm->arena, s, len);
    v->as.string.len = len;
    return v;
}

static Value *make_list(VM *vm, Value **items, size_t len)
{
    Value *v = val_new(vm, VAL_LIST);
    v->as.list.items = items;
    v->as.list.len = len;
    return v;
}

static Value *make_record(VM *vm, Field *fields, size_t len)
{
    Value *v = val_new(vm, VAL_RECORD);
    v->as.record.fields = fields;
    v->as.record.len = len;
    return v;
}

static Value *make_dict(VM *vm, DictEntry *entries, size_t len)
{
    Value *v = val_new(vm, VAL_DICT);
    v->as.dict.entries = entries;
    v->as.dict.len = len;
    return v;
}

static Value *make_closure(VM *vm, const char **params, size_t nparams,
                           Node *body, Env *env)
{
    Value *v = val_new(vm, VAL_CLOSURE);
    v->as.closure.params = params;
    v->as.closure.nparams = nparams;
    v->as.closure.body = body;
    v->as.closure.env = env;
    return v;
}

static Value *make_builtin(VM *vm, const char *name, size_t arity,
                           BuiltinFn fn, Value **args, size_t nargs)
{
    Value *v = val_new(vm, VAL_BUILTIN);
    v->as.builtin.name = name;
    v->as.builtin.arity = arity;
    v->as.builtin.fn = fn;
    v->as.builtin.args = args;
    v->as.builtin.nargs = nargs;
    return v;
}

static Env *env_new(VM *vm, Env *parent, const char *name, Value *value)
{
    Env *env = arena_alloc(&vm->arena, sizeof(*env));
    env->parent = parent;
    env->name = name;
    env->value = value;
    return env;
}

static Value *env_lookup(Env *env, const char *name)
{
    for (; env != NULL; env = env->parent) {
        if (str_eq(env->name, name)) {
            return env->value;
        }
    }
    return NULL;
}

static const char *type_name(const Value *v)
{
    switch (v->kind) {
    case VAL_NUMBER:
        return "number";
    case VAL_STRING:
        return "string";
    case VAL_LIST:
        return "list";
    case VAL_RECORD:
        return "record";
    case VAL_DICT:
        return "dict";
    case VAL_CLOSURE:
    case VAL_BUILTIN:
    case VAL_NATIVE_FN:
        return "function";
    }
    return "value";
}

static size_t record_find(const Value *record, const char *name)
{
    size_t i;
    for (i = 0; i < record->as.record.len; i++) {
        if (str_eq(record->as.record.fields[i].name, name)) {
            return i;
        }
    }
    return NO_INDEX;
}

static int values_equal(const Value *a, const Value *b);
static size_t dict_find(const Value *dict, const Value *key);

static size_t dict_find(const Value *dict, const Value *key)
{
    size_t i;
    for (i = 0; i < dict->as.dict.len; i++) {
        if (values_equal(dict->as.dict.entries[i].key, key)) {
            return i;
        }
    }
    return NO_INDEX;
}

static int values_equal(const Value *a, const Value *b)
{
    if (a->kind != b->kind) {
        return 0;
    }
    switch (a->kind) {
    case VAL_NUMBER:
        return a->as.number == b->as.number;
    case VAL_STRING:
        return a->as.string.len == b->as.string.len &&
               bytes_eq(a->as.string.chars, b->as.string.chars,
                        a->as.string.len);
    case VAL_LIST: {
        size_t i;
        if (a->as.list.len != b->as.list.len) {
            return 0;
        }
        for (i = 0; i < a->as.list.len; i++) {
            if (!values_equal(a->as.list.items[i], b->as.list.items[i])) {
                return 0;
            }
        }
        return 1;
    }
    case VAL_RECORD: {
        size_t i;
        if (a->as.record.len != b->as.record.len) {
            return 0;
        }
        for (i = 0; i < a->as.record.len; i++) {
            size_t j = record_find(b, a->as.record.fields[i].name);
            if (j == NO_INDEX ||
                !values_equal(a->as.record.fields[i].value,
                              b->as.record.fields[j].value)) {
                return 0;
            }
        }
        return 1;
    }
    case VAL_DICT: {
        size_t i;
        if (a->as.dict.len != b->as.dict.len) {
            return 0;
        }
        for (i = 0; i < a->as.dict.len; i++) {
            size_t j = dict_find(b, a->as.dict.entries[i].key);
            if (j == NO_INDEX ||
                !values_equal(a->as.dict.entries[i].value,
                              b->as.dict.entries[j].value)) {
                return 0;
            }
        }
        return 1;
    }
    case VAL_CLOSURE:
    case VAL_BUILTIN:
    case VAL_NATIVE_FN:
        return a == b;
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * Display
 * ---------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} StrBuf;

static void sb_reserve(StrBuf *sb, size_t extra)
{
    size_t need;
    size_t cap;
    if (extra > (size_t)-1 - sb->len - 1) {
        oom();
    }
    need = sb->len + extra + 1;
    if (need <= sb->cap) {
        return;
    }
    cap = sb->cap ? sb->cap : 64;
    while (cap < need) {
        if (cap > ((size_t)-1) / 2) {
            oom();
        }
        cap *= 2;
    }
    sb->data = xrealloc(sb->data, cap);
    sb->cap = cap;
}

static void sb_putn(StrBuf *sb, const char *s, size_t n)
{
    size_t i;
    sb_reserve(sb, n);
    for (i = 0; i < n; i++) {
        sb->data[sb->len++] = s[i];
    }
}

static void sb_puts(StrBuf *sb, const char *s)
{
    sb_putn(sb, s, strlen(s));
}

static void sb_putc(StrBuf *sb, char c)
{
    sb_reserve(sb, 1);
    sb->data[sb->len++] = c;
}

static void append_number(StrBuf *sb, double n)
{
    char buf[64];
    if (isnan(n)) {
        sb_puts(sb, "nan");
        return;
    }
    if (isinf(n)) {
        sb_puts(sb, n < 0 ? "-inf" : "inf");
        return;
    }
    if (n == 0.0) {
        sb_putc(sb, '0');
        return;
    }
    if (n == trunc(n) && fabs(n) < 1e16) {
        snprintf(buf, sizeof(buf), "%.0f", n);
    } else {
        snprintf(buf, sizeof(buf), "%.15g", n);
    }
    sb_puts(sb, buf);
}

static void append_quoted(StrBuf *sb, const char *s, size_t len)
{
    size_t i;
    sb_putc(sb, '"');
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') {
            sb_puts(sb, "\\\"");
        } else if (c == '\\') {
            sb_puts(sb, "\\\\");
        } else if (c == '\n') {
            sb_puts(sb, "\\n");
        } else if (c == '\t') {
            sb_puts(sb, "\\t");
        } else if (c == '\r') {
            sb_puts(sb, "\\r");
        } else if (c < 0x20) {
            char buf[8];
            snprintf(buf, sizeof(buf), "\\u%04x", (unsigned int)c);
            sb_puts(sb, buf);
        } else {
            sb_putc(sb, (char)c);
        }
    }
    sb_putc(sb, '"');
}

static void append_value(StrBuf *sb, const Value *v, int top)
{
    size_t i;
    switch (v->kind) {
    case VAL_NUMBER:
        append_number(sb, v->as.number);
        break;
    case VAL_STRING:
        if (top) {
            sb_putn(sb, v->as.string.chars, v->as.string.len);
        } else {
            append_quoted(sb, v->as.string.chars, v->as.string.len);
        }
        break;
    case VAL_LIST:
        sb_putc(sb, '[');
        for (i = 0; i < v->as.list.len; i++) {
            if (i > 0) {
                sb_puts(sb, ", ");
            }
            append_value(sb, v->as.list.items[i], 0);
        }
        sb_putc(sb, ']');
        break;
    case VAL_RECORD:
        sb_putc(sb, '{');
        for (i = 0; i < v->as.record.len; i++) {
            if (i > 0) {
                sb_puts(sb, ", ");
            }
            sb_puts(sb, v->as.record.fields[i].name);
            sb_puts(sb, ": ");
            append_value(sb, v->as.record.fields[i].value, 0);
        }
        sb_putc(sb, '}');
        break;
    case VAL_DICT:
        sb_putc(sb, '{');
        for (i = 0; i < v->as.dict.len; i++) {
            const Value *key = v->as.dict.entries[i].key;
            if (i > 0) {
                sb_puts(sb, ", ");
            }
            if (key->kind == VAL_STRING) {
                append_quoted(sb, key->as.string.chars, key->as.string.len);
            } else {
                append_number(sb, key->as.number);
            }
            sb_puts(sb, ": ");
            append_value(sb, v->as.dict.entries[i].value, 0);
        }
        sb_putc(sb, '}');
        break;
    case VAL_CLOSURE:
    case VAL_NATIVE_FN:
        sb_puts(sb, "<fn>");
        break;
    case VAL_BUILTIN:
        sb_puts(sb, "<builtin ");
        sb_puts(sb, v->as.builtin.name);
        sb_putc(sb, '>');
        break;
    }
}

static char *value_to_string(VM *vm, const Value *v, int top)
{
    StrBuf sb = {NULL, 0, 0};
    size_t i;
    char *out;

    append_value(&sb, v, top);
    out = arena_alloc(&vm->arena, sb.len + 1);
    for (i = 0; i < sb.len; i++) {
        out[i] = sb.data[i];
    }
    out[sb.len] = '\0';
    free(sb.data);
    return out;
}

/* -------------------------------------------------------------------------
 * Evaluator
 * ---------------------------------------------------------------------- */

static Value *eval(VM *vm, Node *node, Env *env);
static Value *apply_value(VM *vm, Value *fn, Value *arg);
static Value *apply_args(VM *vm, Value *fn, Value **argv, size_t nargs);

static const char *op_symbol(OpKind op)
{
    switch (op) {
    case OP_ADD:
        return "+";
    case OP_SUB:
        return "-";
    case OP_MUL:
        return "*";
    case OP_DIV:
        return "/";
    case OP_MOD:
        return "%";
    case OP_CONCAT:
        return "++";
    case OP_EQ:
        return "==";
    case OP_NE:
        return "!=";
    case OP_LT:
        return "<";
    case OP_LE:
        return "<=";
    case OP_GT:
        return ">";
    case OP_GE:
        return ">=";
    }
    return "?";
}

static Value *eval_binary(VM *vm, OpKind op, Value *left, Value *right,
                          int line, int col)
{
    double a;
    double b;
    int result = 0;

    if (op == OP_EQ) {
        return make_number(vm, values_equal(left, right) ? 1.0 : 0.0);
    }
    if (op == OP_NE) {
        return make_number(vm, values_equal(left, right) ? 0.0 : 1.0);
    }

    if (op == OP_CONCAT) {
        if (left->kind == VAL_STRING && right->kind == VAL_STRING) {
            size_t alen = left->as.string.len;
            size_t blen = right->as.string.len;
            char *buf = arena_alloc(&vm->arena, alen + blen + 1);
            size_t i;
            for (i = 0; i < alen; i++) {
                buf[i] = left->as.string.chars[i];
            }
            for (i = 0; i < blen; i++) {
                buf[alen + i] = right->as.string.chars[i];
            }
            buf[alen + blen] = '\0';
            return make_string(vm, buf, alen + blen);
        }
        if (left->kind == VAL_LIST && right->kind == VAL_LIST) {
            size_t alen = left->as.list.len;
            size_t blen = right->as.list.len;
            Value **items = NULL;
            size_t i;
            if (alen + blen > 0) {
                items = arena_alloc(&vm->arena, (alen + blen) * sizeof(*items));
                for (i = 0; i < alen; i++) {
                    items[i] = left->as.list.items[i];
                }
                for (i = 0; i < blen; i++) {
                    items[alen + i] = right->as.list.items[i];
                }
            }
            return make_list(vm, items, alen + blen);
        }
        vm_error(vm, "runtime", line, col,
                 "Operator '++' joins two strings or two lists, got %s and %s.",
                 type_name(left), type_name(right));
        return NULL;
    }

    if (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV ||
        op == OP_MOD) {
        if (left->kind != VAL_NUMBER || right->kind != VAL_NUMBER) {
            vm_error(vm, "runtime", line, col,
                     "Operator '%s' needs two numbers, got %s and %s.",
                     op_symbol(op), type_name(left), type_name(right));
            return NULL;
        }
        a = left->as.number;
        b = right->as.number;
        switch (op) {
        case OP_ADD:
            return make_number(vm, a + b);
        case OP_SUB:
            return make_number(vm, a - b);
        case OP_MUL:
            return make_number(vm, a * b);
        case OP_DIV:
            return make_number(vm, b == 0.0 ? 0.0 : a / b);
        case OP_MOD: {
            double rem;
            if (b == 0.0) {
                return make_number(vm, 0.0);
            }
            rem = fmod(a, b);
            if (rem != 0.0 && ((rem < 0.0) != (b < 0.0))) {
                rem += b;
            }
            return make_number(vm, rem);
        }
        default:
            break;
        }
    }

    if (op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE) {
        if (left->kind == VAL_NUMBER && right->kind == VAL_NUMBER) {
            a = left->as.number;
            b = right->as.number;
        } else if (left->kind == VAL_STRING && right->kind == VAL_STRING) {
            int cmp = str_compare(left->as.string.chars, left->as.string.len,
                                  right->as.string.chars, right->as.string.len);
            a = (double)cmp;
            b = 0.0;
        } else {
            vm_error(vm, "runtime", line, col,
                     "Operator '%s' compares two numbers or two strings, got %s and %s.",
                     op_symbol(op), type_name(left), type_name(right));
            return NULL;
        }
        switch (op) {
        case OP_LT:
            result = a < b;
            break;
        case OP_LE:
            result = a <= b;
            break;
        case OP_GT:
            result = a > b;
            break;
        case OP_GE:
            result = a >= b;
            break;
        default:
            break;
        }
        return make_number(vm, result ? 1.0 : 0.0);
    }

    vm_error(vm, "runtime", line, col, "Unknown operator '%s'.",
             op_symbol(op));
    return NULL;
}

static Value *eval_call(VM *vm, Node *node, Env *env)
{
    Value *fn = eval(vm, node->as.call.func, env);
    Value **argv = NULL;
    size_t nargs = node->as.call.nargs;
    size_t i;

    if (fn == NULL) {
        return NULL;
    }
    if (nargs > 0) {
        argv = arena_alloc(&vm->arena, nargs * sizeof(*argv));
        for (i = 0; i < nargs; i++) {
            argv[i] = eval(vm, node->as.call.args[i], env);
            if (argv[i] == NULL) {
                return NULL;
            }
        }
    }
    fn = apply_args(vm, fn, argv, nargs);
    if (vm->failed) {
        attach_pos(vm, node->line, node->col);
        return NULL;
    }
    return fn;
}

static Value *eval(VM *vm, Node *node, Env *env)
{
    switch (node->kind) {
    case N_NUMBER:
        return make_number(vm, node->as.number);

    case N_STRING:
        return make_string(vm, node->as.string.data, node->as.string.len);

    case N_VAR: {
        Value *v = env_lookup(env, node->as.name);
        if (v == NULL) {
            vm_error(vm, "runtime", node->line, node->col,
                     "Undefined name '%s'.", node->as.name);
        }
        return v;
    }

    case N_LIST: {
        size_t n = node->as.list.len;
        Value **items = NULL;
        size_t i;
        if (n > 0) {
            items = arena_alloc(&vm->arena, n * sizeof(*items));
            for (i = 0; i < n; i++) {
                items[i] = eval(vm, node->as.list.items[i], env);
                if (items[i] == NULL) {
                    return NULL;
                }
            }
        }
        return make_list(vm, items, n);
    }

    case N_RECORD: {
        size_t n = node->as.record.len;
        Field *fields = NULL;
        size_t i;
        if (n > 0) {
            fields = arena_alloc(&vm->arena, n * sizeof(*fields));
            for (i = 0; i < n; i++) {
                Value *value = eval(vm, node->as.record.values[i], env);
                if (value == NULL) {
                    return NULL;
                }
                fields[i].name = node->as.record.names[i];
                fields[i].value = value;
            }
        }
        return make_record(vm, fields, n);
    }

    case N_FN:
        return make_closure(vm, node->as.fn.params, node->as.fn.nparams,
                            node->as.fn.body, env);

    case N_LET: {
        Value *value = eval(vm, node->as.let.value, env);
        Env *frame;
        if (value == NULL) {
            return NULL;
        }
        frame = env_new(vm, env, node->as.let.name, value);
        return eval(vm, node->as.let.body, frame);
    }

    case N_FIELD: {
        Value *obj = eval(vm, node->as.field.obj, env);
        size_t idx;
        if (obj == NULL) {
            return NULL;
        }
        if (obj->kind != VAL_RECORD) {
            vm_error(vm, "runtime", node->line, node->col,
                     "Only records have fields; got %s.", type_name(obj));
            return NULL;
        }
        idx = record_find(obj, node->as.field.name);
        if (idx == NO_INDEX) {
            vm_error(vm, "runtime", node->line, node->col,
                     "Record has no field '%s'.", node->as.field.name);
            return NULL;
        }
        return obj->as.record.fields[idx].value;
    }

    case N_UNARY: {
        Value *operand = eval(vm, node->as.unary.operand, env);
        if (operand == NULL) {
            return NULL;
        }
        if (operand->kind != VAL_NUMBER) {
            vm_error(vm, "runtime", node->line, node->col,
                     "Unary '-' needs a number, got %s.", type_name(operand));
            return NULL;
        }
        return make_number(vm, -operand->as.number);
    }

    case N_BINARY: {
        Value *left = eval(vm, node->as.binary.left, env);
        Value *right;
        if (left == NULL) {
            return NULL;
        }
        right = eval(vm, node->as.binary.right, env);
        if (right == NULL) {
            return NULL;
        }
        return eval_binary(vm, node->as.binary.op, left, right, node->line,
                           node->col);
    }

    case N_CALL:
        return eval_call(vm, node, env);
    }

    vm_error(vm, "runtime", node->line, node->col,
             "Unknown expression node.");
    return NULL;
}

static Value *apply_args(VM *vm, Value *fn, Value **argv, size_t nargs)
{
    size_t i = 0;

    while (i < nargs) {
        if (fn->kind == VAL_BUILTIN) {
            size_t arity = fn->as.builtin.arity;
            size_t have = fn->as.builtin.nargs;
            size_t take = arity - have;
            size_t total;
            Value **args;
            size_t j;

            if (take > nargs - i) {
                take = nargs - i;
            }
            total = have + take;
            args = arena_alloc(&vm->arena, total * sizeof(*args));
            for (j = 0; j < have; j++) {
                args[j] = fn->as.builtin.args[j];
            }
            for (j = 0; j < take; j++) {
                args[have + j] = argv[i + j];
            }
            if (total == arity) {
                fn = fn->as.builtin.fn(vm, args);
                if (vm->failed) {
                    return NULL;
                }
            } else {
                fn = make_builtin(vm, fn->as.builtin.name, arity,
                                  fn->as.builtin.fn, args, total);
            }
            i += take;
            continue;
        }

        if (fn->kind == VAL_NATIVE_FN) {
            fn = fn->as.native_fn.fn(vm, fn->as.native_fn.env, argv[i]);
            if (fn == NULL || vm->failed) {
                return NULL;
            }
            i++;
            continue;
        }

        if (fn->kind == VAL_CLOSURE) {
            size_t nparams = fn->as.closure.nparams;
            size_t take = nparams < nargs - i ? nparams : nargs - i;
            Env *env = fn->as.closure.env;
            size_t j;

            for (j = 0; j < take; j++) {
                env = env_new(vm, env, fn->as.closure.params[j],
                              argv[i + j]);
            }
            if (take == nparams) {
                fn = eval(vm, fn->as.closure.body, env);
                if (fn == NULL) {
                    return NULL;
                }
            } else {
                fn = make_closure(vm, fn->as.closure.params + take,
                                  nparams - take, fn->as.closure.body, env);
            }
            i += take;
            continue;
        }

        vm_error(vm, "runtime", 0, 0, "Cannot call a %s as a function.",
                 type_name(fn));
        return NULL;
    }
    return fn;
}

static Value *apply_value(VM *vm, Value *fn, Value *arg)
{
    return apply_args(vm, fn, &arg, 1);
}

/* -------------------------------------------------------------------------
 * Builtin checks
 * ---------------------------------------------------------------------- */

static int need_number(VM *vm, const Value *v, const char *who, double *out)
{
    if (v->kind != VAL_NUMBER) {
        vm_error(vm, "runtime", 0, 0, "%s needs a number, got %s.", who,
                 type_name(v));
        return 0;
    }
    *out = v->as.number;
    return 1;
}

static int need_int(VM *vm, const Value *v, const char *who, long long *out)
{
    double d;
    if (!need_number(vm, v, who, &d)) {
        return 0;
    }
    if (!isfinite(d)) {
        vm_error(vm, "runtime", 0, 0, "%s needs a finite number.", who);
        return 0;
    }
    if (d > 9.0e15 || d < -9.0e15) {
        vm_error(vm, "runtime", 0, 0,
                 "%s needs a number that fits in a 64-bit integer.", who);
        return 0;
    }
    *out = (long long)d;
    return 1;
}

static const Value *need_string(VM *vm, const Value *v, const char *who)
{
    if (v->kind != VAL_STRING) {
        vm_error(vm, "runtime", 0, 0, "%s needs a string, got %s.", who,
                 type_name(v));
        return NULL;
    }
    return v;
}

static Value *need_list(VM *vm, Value *v, const char *who)
{
    if (v->kind != VAL_LIST) {
        vm_error(vm, "runtime", 0, 0, "%s needs a list, got %s.", who,
                 type_name(v));
        return NULL;
    }
    return v;
}

static Value *need_dict(VM *vm, Value *v, const char *who)
{
    if (v->kind != VAL_DICT) {
        vm_error(vm, "runtime", 0, 0, "%s needs a dict, got %s.", who,
                 type_name(v));
        return NULL;
    }
    return v;
}

static Value *need_record(VM *vm, Value *v, const char *who)
{
    if (v->kind != VAL_RECORD) {
        vm_error(vm, "runtime", 0, 0, "%s needs a record, got %s.", who,
                 type_name(v));
        return NULL;
    }
    return v;
}

static int need_func(VM *vm, const Value *v, const char *who)
{
    if (v->kind != VAL_CLOSURE && v->kind != VAL_BUILTIN &&
        v->kind != VAL_NATIVE_FN) {
        vm_error(vm, "runtime", 0, 0, "%s needs a function, got %s.", who,
                 type_name(v));
        return 0;
    }
    return 1;
}

static int need_key(VM *vm, const Value *v, const char *who)
{
    if (v->kind != VAL_STRING && v->kind != VAL_NUMBER) {
        vm_error(vm, "runtime", 0, 0,
                 "%s needs a string or number key, got %s.", who,
                 type_name(v));
        return 0;
    }
    return 1;
}

static int need_indicator(VM *vm, const Value *v, const char *who, int *out)
{
    double d;
    if (v->kind != VAL_NUMBER) {
        vm_error(vm, "runtime", 0, 0,
                 "%s needs its function to return a number (1 for yes, 0 for no), got %s.",
                 who, type_name(v));
        return 0;
    }
    d = v->as.number;
    *out = d != 0.0 ? 1 : 0;
    return 1;
}

static int is_seq(const Value *v)
{
    return v->kind == VAL_LIST || v->kind == VAL_STRING;
}

static int value_less(const Value *a, const Value *b, int numbers)
{
    if (numbers) {
        return a->as.number < b->as.number;
    }
    return str_compare(a->as.string.chars, a->as.string.len,
                       b->as.string.chars, b->as.string.len) < 0;
}

/* -------------------------------------------------------------------------
 * Higher-order builtins
 * ---------------------------------------------------------------------- */

static Value *bi_map(VM *vm, Value **args)
{
    Value *xs;
    Value **items = NULL;
    size_t n;
    size_t i;

    if (!need_func(vm, args[0], "map")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "map");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n > 0) {
        items = arena_alloc(&vm->arena, n * sizeof(*items));
        for (i = 0; i < n; i++) {
            items[i] = apply_value(vm, args[0], xs->as.list.items[i]);
            if (vm->failed) {
                return NULL;
            }
        }
    }
    return make_list(vm, items, n);
}

static void par_vm_init(VM *vm, VM *parent)
{
    vm->arena.head = NULL;
    vm->globals = parent->globals;
    vm->failed = 0;
    vm->phase = "";
    vm->line = 0;
    vm->col = 0;
    vm->msg[0] = '\0';
    vm->argc = 0;
    vm->argv = NULL;
    vm->exit_code = 0;
    vm->suppress_final = 0;
    vm->in_parallel_worker = 1;
    vm->source_path = parent->source_path;
    vm->n_include_dirs = 0;
    vm->gov_malloc_limit = parent->gov_malloc_limit;
    vm->gov_malloc_used = 0.0;
    vm->gov_thread_limit = parent->gov_thread_limit;
    vm->gov_thread_active = 0.0;
    vm->gov_hardened = parent->gov_hardened;
}

typedef struct {
    Value *fn;
    Value **items;
    Value **out;
    size_t n;
    size_t chunk;
    atomic_size_t next;
    atomic_int stop;
} ParWork;

typedef struct {
    VM vm;
    pthread_t thread;
    ParWork *work;
    int thread_started;
} ParWorker;

static void par_run_chunks(VM *vm, ParWork *work)
{
    size_t start;
    size_t end;
    size_t i;

    for (;;) {
        if (atomic_load_explicit(&work->stop, memory_order_relaxed)) {
            return;
        }
        start = atomic_fetch_add_explicit(&work->next, work->chunk,
                                          memory_order_relaxed);
        if (start >= work->n) {
            return;
        }
        if (work->chunk > work->n - start) {
            end = work->n;
        } else {
            end = start + work->chunk;
        }
        for (i = start; i < end; i++) {
            work->out[i] = apply_value(vm, work->fn, work->items[i]);
            if (vm->failed) {
                atomic_store_explicit(&work->stop, 1, memory_order_relaxed);
                return;
            }
        }
    }
}

static void *par_worker_main(void *arg)
{
    ParWorker *w = arg;
    par_run_chunks(&w->vm, w->work);
    return NULL;
}

static Value *bi_par_map(VM *vm, Value **args)
{
    Value *xs;
    Value **out;
    Value **items;
    ParWorker *workers;
    ParWork work;
    size_t n;
    size_t threads;
    size_t t;
    size_t i;
    long ncpu;
    int any_failed;

    if (!need_func(vm, args[0], "par_map")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "par_map");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n == 0) {
        return make_list(vm, NULL, 0);
    }
    ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) {
        ncpu = 1;
    }
    threads = (size_t)ncpu;
    if (vm->gov_thread_limit > 0.0) {
        threads = (size_t)vm->gov_thread_limit;
    }
    if (threads > 64) {
        threads = 64;
    }
    if (threads > n) {
        threads = n;
    }
    if (vm->in_parallel_worker || threads <= 1) {
        items = arena_alloc(&vm->arena, n * sizeof(*items));
        for (i = 0; i < n; i++) {
            items[i] = apply_value(vm, args[0], xs->as.list.items[i]);
            if (vm->failed) {
                return NULL;
            }
        }
        return make_list(vm, items, n);
    }

    out = arena_alloc(&vm->arena, n * sizeof(*out));
    workers = xmalloc((threads - 1) * sizeof(*workers));
    work.fn = args[0];
    work.items = xs->as.list.items;
    work.out = out;
    work.n = n;
    work.chunk = n / (threads * 8);
    if (work.chunk < 1) {
        work.chunk = 1;
    }
    atomic_init(&work.next, 0);
    atomic_init(&work.stop, 0);
    for (t = 1; t < threads; t++) {
        ParWorker *w = &workers[t - 1];
        w->work = &work;
        w->thread_started = 0;
        par_vm_init(&w->vm, vm);
        if (pthread_create(&w->thread, NULL, par_worker_main, w) == 0) {
            w->thread_started = 1;
        }
    }

    par_run_chunks(vm, &work);

    for (t = 1; t < threads; t++) {
        ParWorker *w = &workers[t - 1];
        if (w->thread_started) {
            (void)pthread_join(w->thread, NULL);
        }
    }

    any_failed = vm->failed;
    for (t = 1; t < threads; t++) {
        ParWorker *w = &workers[t - 1];
        if (w->vm.failed) {
            any_failed = 1;
        }
    }

    if (!vm->failed) {
        for (t = 1; t < threads; t++) {
            ParWorker *w = &workers[t - 1];
            if (w->vm.failed) {
                vm_error(vm, w->vm.phase, w->vm.line, w->vm.col, "%s",
                         w->vm.msg);
                any_failed = 1;
                break;
            }
        }
    }

    for (t = 1; t < threads; t++) {
        ParWorker *w = &workers[t - 1];
        if (any_failed) {
            arena_free(&w->vm.arena);
        } else {
            arena_absorb(&vm->arena, &w->vm.arena);
        }
    }
    free(workers);
    if (any_failed || vm->failed) {
        return NULL;
    }
    return make_list(vm, out, n);
}

static Value *bi_keep(VM *vm, Value **args)
{
    Value *xs;
    Value **out;
    size_t n;
    size_t count = 0;
    size_t i;

    if (!need_func(vm, args[0], "keep")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "keep");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n == 0) {
        return make_list(vm, NULL, 0);
    }
    out = arena_alloc(&vm->arena, n * sizeof(*out));
    for (i = 0; i < n; i++) {
        Value *res = apply_value(vm, args[0], xs->as.list.items[i]);
        int yes = 0;
        if (vm->failed) {
            return NULL;
        }
        if (!need_indicator(vm, res, "keep", &yes)) {
            return NULL;
        }
        if (yes) {
            out[count++] = xs->as.list.items[i];
        }
    }
    return make_list(vm, count > 0 ? out : NULL, count);
}

static Value *bi_any(VM *vm, Value **args)
{
    Value *xs;
    size_t n;
    size_t i;
    int found = 0;

    if (!need_func(vm, args[0], "any")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "any");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    for (i = 0; i < n; i++) {
        Value *res = apply_value(vm, args[0], xs->as.list.items[i]);
        int yes = 0;
        if (vm->failed) {
            return NULL;
        }
        if (!need_indicator(vm, res, "any", &yes)) {
            return NULL;
        }
        if (yes) {
            found = 1;
        }
    }
    return make_number(vm, found ? 1.0 : 0.0);
}

static Value *bi_all(VM *vm, Value **args)
{
    Value *xs;
    size_t n;
    size_t i;
    int ok = 1;

    if (!need_func(vm, args[0], "all")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "all");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    for (i = 0; i < n; i++) {
        Value *res = apply_value(vm, args[0], xs->as.list.items[i]);
        int yes = 0;
        if (vm->failed) {
            return NULL;
        }
        if (!need_indicator(vm, res, "all", &yes)) {
            return NULL;
        }
        if (!yes) {
            ok = 0;
        }
    }
    return make_number(vm, ok ? 1.0 : 0.0);
}

static Value *bi_foldl(VM *vm, Value **args)
{
    Value *xs;
    Value *acc = args[1];
    size_t n;
    size_t i;

    if (!need_func(vm, args[0], "foldl")) {
        return NULL;
    }
    xs = need_list(vm, args[2], "foldl");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    for (i = 0; i < n; i++) {
        Value *pair[2];
        pair[0] = acc;
        pair[1] = xs->as.list.items[i];
        acc = apply_args(vm, args[0], pair, 2);
        if (vm->failed) {
            return NULL;
        }
    }
    return acc;
}

static Value *bi_foldr(VM *vm, Value **args)
{
    Value *xs;
    Value *acc = args[1];
    size_t n;
    size_t i;

    if (!need_func(vm, args[0], "foldr")) {
        return NULL;
    }
    xs = need_list(vm, args[2], "foldr");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    for (i = n; i > 0; i--) {
        Value *pair[2];
        pair[0] = xs->as.list.items[i - 1];
        pair[1] = acc;
        acc = apply_args(vm, args[0], pair, 2);
        if (vm->failed) {
            return NULL;
        }
    }
    return acc;
}

static Value *bi_flatten(VM *vm, Value **args)
{
    Value *xs;
    Value **items = NULL;
    size_t total = 0;
    size_t count = 0;
    size_t i;
    size_t j;

    xs = need_list(vm, args[0], "flatten");
    if (xs == NULL) {
        return NULL;
    }
    for (i = 0; i < xs->as.list.len; i++) {
        Value *inner = xs->as.list.items[i];
        if (inner->kind != VAL_LIST) {
            vm_error(vm, "runtime", 0, 0, "flatten needs a list, got %s.",
                     type_name(inner));
            return NULL;
        }
        total += inner->as.list.len;
    }
    if (total > 0) {
        items = arena_alloc(&vm->arena, total * sizeof(*items));
        for (i = 0; i < xs->as.list.len; i++) {
            Value *inner = xs->as.list.items[i];
            for (j = 0; j < inner->as.list.len; j++) {
                items[count++] = inner->as.list.items[j];
            }
        }
    }
    return make_list(vm, items, count);
}

static Value *bi_range(VM *vm, Value **args)
{
    long long n;
    long long i;
    Value **items;

    if (!need_int(vm, args[0], "range", &n)) {
        return NULL;
    }
    if (n <= 0) {
        return make_list(vm, NULL, 0);
    }
    if (n > 10000000) {
        vm_error(vm, "runtime", 0, 0, "range is limited to 10000000 items.");
        return NULL;
    }
    items = arena_alloc(&vm->arena, (size_t)n * sizeof(*items));
    for (i = 0; i < n; i++) {
        items[i] = make_number(vm, (double)i);
    }
    return make_list(vm, items, (size_t)n);
}

/* -------------------------------------------------------------------------
 * List and string builtins
 * ---------------------------------------------------------------------- */

static size_t utf8_seq_len(const char *s, size_t remaining)
{
    unsigned char c;
    size_t want;
    size_t i;

    if (remaining == 0) {
        return 0;
    }
    c = (unsigned char)s[0];
    if (c < 0x80) {
        return 1;
    }
    if ((c & 0xE0) == 0xC0) {
        want = 2;
    } else if ((c & 0xF0) == 0xE0) {
        want = 3;
    } else if ((c & 0xF8) == 0xF0) {
        want = 4;
    } else {
        return 1;
    }
    if (want > remaining) {
        return 1;
    }
    for (i = 1; i < want; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) {
            return 1;
        }
    }
    return want;
}

static size_t utf8_count(const char *s, size_t len)
{
    size_t i = 0;
    size_t count = 0;

    while (i < len) {
        i += utf8_seq_len(s + i, len - i);
        count++;
    }
    return count;
}

static size_t utf8_byte_index(const char *s, size_t len, size_t index)
{
    size_t i = 0;
    size_t count = 0;

    while (i < len && count < index) {
        i += utf8_seq_len(s + i, len - i);
        count++;
    }
    return i;
}

static Value *bi_length(VM *vm, Value **args)
{
    Value *v = args[0];
    if (v->kind == VAL_LIST) {
        return make_number(vm, (double)v->as.list.len);
    }
    if (v->kind == VAL_STRING) {
        return make_number(vm,
            (double)utf8_count(v->as.string.chars, v->as.string.len));
    }
    if (v->kind == VAL_DICT) {
        return make_number(vm, (double)v->as.dict.len);
    }
    vm_error(vm, "runtime", 0, 0,
             "length needs a list, string, or dict, got %s.", type_name(v));
    return NULL;
}

static Value *bi_reverse(VM *vm, Value **args)
{
    Value *v = args[0];
    size_t n;
    size_t i;

    if (v->kind == VAL_LIST) {
        Value **items;
        n = v->as.list.len;
        if (n == 0) {
            return make_list(vm, NULL, 0);
        }
        items = arena_alloc(&vm->arena, n * sizeof(*items));
        for (i = 0; i < n; i++) {
            items[i] = v->as.list.items[n - 1 - i];
        }
        return make_list(vm, items, n);
    }
    if (v->kind == VAL_STRING) {
        n = v->as.string.len;
        if (n == 0) {
            return make_string(vm, "", 0);
        }
        {
            size_t count = utf8_count(v->as.string.chars, n);
            size_t *offsets = arena_alloc(&vm->arena,
                                          count * sizeof(*offsets));
            char *buf = arena_alloc(&vm->arena, n + 1);
            size_t pos = 0;
            size_t k;
            size_t out = 0;
            for (i = 0; i < count; i++) {
                offsets[i] = pos;
                pos += utf8_seq_len(v->as.string.chars + pos, n - pos);
            }
            for (k = 0; k < count; k++) {
                size_t off = offsets[count - 1 - k];
                size_t clen = utf8_seq_len(v->as.string.chars + off, n - off);
                for (i = 0; i < clen; i++) {
                    buf[out++] = v->as.string.chars[off + i];
                }
            }
            buf[out] = '\0';
            return make_string(vm, buf, out);
        }
    }
    vm_error(vm, "runtime", 0, 0, "reverse needs a list or a string, got %s.",
             type_name(v));
    return NULL;
}

static Value *bi_sort(VM *vm, Value **args)
{
    Value *xs;
    Value **items;
    size_t n;
    size_t i;
    int all_numbers = 1;
    int all_strings = 1;

    xs = need_list(vm, args[0], "sort");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n == 0) {
        return make_list(vm, NULL, 0);
    }
    for (i = 0; i < n; i++) {
        Value *item = xs->as.list.items[i];
        if (item->kind != VAL_NUMBER) {
            all_numbers = 0;
        }
        if (item->kind != VAL_STRING) {
            all_strings = 0;
        }
    }
    if (!all_numbers && !all_strings) {
        vm_error(vm, "runtime", 0, 0,
                 "sort needs a list of only numbers or only strings.");
        return NULL;
    }
    items = arena_alloc(&vm->arena, n * sizeof(*items));
    for (i = 0; i < n; i++) {
        items[i] = xs->as.list.items[i];
    }
    for (i = 1; i < n; i++) {
        Value *key = items[i];
        size_t j = i;
        while (j > 0 && value_less(key, items[j - 1], all_numbers)) {
            items[j] = items[j - 1];
            j--;
        }
        items[j] = key;
    }
    return make_list(vm, items, n);
}

typedef struct {
    double key;
    Value *value;
} SortItem;

static Value *bi_sort_by(VM *vm, Value **args)
{
    Value *xs;
    SortItem *arr;
    Value **items;
    size_t n;
    size_t i;

    if (!need_func(vm, args[0], "sort_by")) {
        return NULL;
    }
    xs = need_list(vm, args[1], "sort_by");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n == 0) {
        return make_list(vm, NULL, 0);
    }
    arr = arena_alloc(&vm->arena, n * sizeof(*arr));
    for (i = 0; i < n; i++) {
        Value *key = apply_value(vm, args[0], xs->as.list.items[i]);
        if (vm->failed) {
            return NULL;
        }
        if (!need_number(vm, key, "sort_by key function", &arr[i].key)) {
            return NULL;
        }
        arr[i].value = xs->as.list.items[i];
    }
    for (i = 1; i < n; i++) {
        SortItem cur = arr[i];
        size_t j = i;
        while (j > 0 && arr[j - 1].key > cur.key) {
            arr[j] = arr[j - 1];
            j--;
        }
        arr[j] = cur;
    }
    items = arena_alloc(&vm->arena, n * sizeof(*items));
    for (i = 0; i < n; i++) {
        items[i] = arr[i].value;
    }
    return make_list(vm, items, n);
}

static Value *bi_take(VM *vm, Value **args)
{
    long long k;
    Value *xs = args[1];
    size_t n;
    size_t i;

    if (!need_int(vm, args[0], "take", &k)) {
        return NULL;
    }
    if (xs->kind == VAL_LIST) {
        n = xs->as.list.len;
        if (k <= 0) {
            return make_list(vm, NULL, 0);
        }
        if (k >= (long long)n) {
            return xs;
        }
        {
            Value **items = arena_alloc(&vm->arena, (size_t)k * sizeof(*items));
            for (i = 0; i < (size_t)k; i++) {
                items[i] = xs->as.list.items[i];
            }
            return make_list(vm, items, (size_t)k);
        }
    }
    if (xs->kind == VAL_STRING) {
        size_t count = utf8_count(xs->as.string.chars, xs->as.string.len);
        if (k <= 0) {
            return make_string(vm, "", 0);
        }
        if ((unsigned long long)k >= (unsigned long long)count) {
            return xs;
        }
        return make_string(vm, xs->as.string.chars,
                           utf8_byte_index(xs->as.string.chars,
                                           xs->as.string.len, (size_t)k));
    }
    vm_error(vm, "runtime", 0, 0, "take needs a list or a string, got %s.",
             type_name(xs));
    return NULL;
}

static Value *bi_drop(VM *vm, Value **args)
{
    long long k;
    Value *xs = args[1];
    size_t n;
    size_t start;
    size_t i;

    if (!need_int(vm, args[0], "drop", &k)) {
        return NULL;
    }
    if (xs->kind == VAL_LIST) {
        n = xs->as.list.len;
        if (k <= 0) {
            return xs;
        }
        if (k >= (long long)n) {
            return make_list(vm, NULL, 0);
        }
        start = (size_t)k;
        {
            Value **items =
                arena_alloc(&vm->arena, (n - start) * sizeof(*items));
            for (i = 0; i < n - start; i++) {
                items[i] = xs->as.list.items[start + i];
            }
            return make_list(vm, items, n - start);
        }
    }
    if (xs->kind == VAL_STRING) {
        size_t count = utf8_count(xs->as.string.chars, xs->as.string.len);
        if (k <= 0) {
            return xs;
        }
        if ((unsigned long long)k >= (unsigned long long)count) {
            return make_string(vm, "", 0);
        }
        start = utf8_byte_index(xs->as.string.chars, xs->as.string.len,
                                (size_t)k);
        return make_string(vm, xs->as.string.chars + start,
                           xs->as.string.len - start);
    }
    vm_error(vm, "runtime", 0, 0, "drop needs a list or a string, got %s.",
             type_name(xs));
    return NULL;
}

static Value *bi_first(VM *vm, Value **args)
{
    Value *xs = args[1];
    if (xs->kind == VAL_LIST) {
        if (xs->as.list.len == 0) {
            return args[0];
        }
        return xs->as.list.items[0];
    }
    if (xs->kind == VAL_STRING) {
        if (xs->as.string.len == 0) {
            return args[0];
        }
        return make_string(vm, xs->as.string.chars,
                           utf8_seq_len(xs->as.string.chars, xs->as.string.len));
    }
    vm_error(vm, "runtime", 0, 0, "first needs a list or a string, got %s.",
             type_name(xs));
    return NULL;
}

static Value *bi_last(VM *vm, Value **args)
{
    Value *xs = args[1];
    if (xs->kind == VAL_LIST) {
        if (xs->as.list.len == 0) {
            return args[0];
        }
        return xs->as.list.items[xs->as.list.len - 1];
    }
    if (xs->kind == VAL_STRING) {
        size_t start;
        if (xs->as.string.len == 0) {
            return args[0];
        }
        start = xs->as.string.len - 1;
        while (start > 0 &&
               (((unsigned char)xs->as.string.chars[start] & 0xC0) == 0x80)) {
            start--;
        }
        return make_string(vm, xs->as.string.chars + start,
                           xs->as.string.len - start);
    }
    vm_error(vm, "runtime", 0, 0, "last needs a list or a string, got %s.",
             type_name(xs));
    return NULL;
}

static Value *bi_choose(VM *vm, Value **args)
{
    long long flag;
    if (!need_int(vm, args[0], "choose", &flag)) {
        return NULL;
    }
    return flag == 1 ? args[1] : args[2];
}

static Value *bi_at(VM *vm, Value **args)
{
    long long i;
    Value *xs = args[2];

    if (!need_int(vm, args[0], "at", &i)) {
        return NULL;
    }
    if (!is_seq(xs)) {
        vm_error(vm, "runtime", 0, 0, "at needs a list or a string, got %s.",
                 type_name(xs));
        return NULL;
    }
    if (xs->kind == VAL_LIST) {
        if (i < 0 || (unsigned long long)i >= (unsigned long long)xs->as.list.len) {
            return args[1];
        }
        return xs->as.list.items[(size_t)i];
    }
    {
        size_t count = utf8_count(xs->as.string.chars, xs->as.string.len);
        size_t offset;
        size_t clen;
        if (i < 0 || (unsigned long long)i >= (unsigned long long)count) {
            return args[1];
        }
        offset = utf8_byte_index(xs->as.string.chars, xs->as.string.len,
                                 (size_t)i);
        clen = utf8_seq_len(xs->as.string.chars + offset,
                            xs->as.string.len - offset);
        return make_string(vm, xs->as.string.chars + offset, clen);
    }
}

static Value *bi_str(VM *vm, Value **args)
{
    char *text = value_to_string(vm, args[0], 1);
    return make_string(vm, text, strlen(text));
}

static Value *bi_num(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "num");
    const char *s;
    size_t len;
    size_t start = 0;
    size_t end;
    char *tmp;
    char *stop;
    double val;
    size_t q = 0;

    if (sv == NULL) {
        return NULL;
    }
    s = sv->as.string.chars;
    len = sv->as.string.len;
    end = len;
    while (start < end && isspace((unsigned char)s[start])) {
        start++;
    }
    while (end > start && isspace((unsigned char)s[end - 1])) {
        end--;
    }
    if (start == end) {
        return make_number(vm, 0.0);
    }
    tmp = str_dup_n(&vm->arena, s + start, end - start);
    if (tmp[q] == '+' || tmp[q] == '-') {
        q++;
    }
    if (tmp[q] == '0' && (tmp[q + 1] == 'x' || tmp[q + 1] == 'X')) {
        return make_number(vm, 0.0);
    }
    val = strtod(tmp, &stop);
    if (stop == tmp) {
        return make_number(vm, 0.0);
    }
    while (*stop != '\0' && isspace((unsigned char)*stop)) {
        stop++;
    }
    if (*stop != '\0' || !isfinite(val)) {
        return make_number(vm, 0.0);
    }
    return make_number(vm, val);
}

static Value *bi_chars(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "chars");
    Value **items = NULL;
    size_t n;
    size_t i;

    if (sv == NULL) {
        return NULL;
    }
    n = utf8_count(sv->as.string.chars, sv->as.string.len);
    if (n > 0) {
        size_t pos = 0;
        items = arena_alloc(&vm->arena, n * sizeof(*items));
        for (i = 0; i < n; i++) {
            size_t clen = utf8_seq_len(sv->as.string.chars + pos,
                                       sv->as.string.len - pos);
            items[i] = make_string(vm, sv->as.string.chars + pos, clen);
            pos += clen;
        }
    }
    return make_list(vm, items, n);
}

static Value *bi_ord(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "ord");
    const char *s;
    size_t len;
    size_t n;
    size_t i;
    unsigned long cp;

    if (sv == NULL) {
        return NULL;
    }
    s = sv->as.string.chars;
    len = sv->as.string.len;
    if (len == 0) {
        vm_error(vm, "runtime", 0, 0, "ord needs a non-empty string.");
        return NULL;
    }
    n = utf8_seq_len(s, len);
    if (n == 1) {
        cp = (unsigned long)(unsigned char)s[0];
    } else if (n == 2) {
        cp = (unsigned long)((unsigned char)s[0] & 0x1F);
    } else if (n == 3) {
        cp = (unsigned long)((unsigned char)s[0] & 0x0F);
    } else {
        cp = (unsigned long)((unsigned char)s[0] & 0x07);
    }
    for (i = 1; i < n; i++) {
        cp = (cp << 6) | (unsigned long)((unsigned char)s[i] & 0x3F);
    }
    return make_number(vm, (double)cp);
}

static Value *bi_split(VM *vm, Value **args)
{
    const Value *sep = need_string(vm, args[0], "split");
    const Value *sv = need_string(vm, args[1], "split");
    Value **items;
    size_t n;
    size_t count = 0;
    size_t start = 0;
    size_t i = 0;

    if (sep == NULL || sv == NULL) {
        return NULL;
    }
    n = sv->as.string.len;
    if (sep->as.string.len == 0) {
        Value *list = bi_chars(vm, args + 1);
        return list;
    }
    items = arena_alloc(&vm->arena, (n + 1) * sizeof(*items));
    while (i + sep->as.string.len <= n) {
        if (bytes_eq(sv->as.string.chars + i, sep->as.string.chars,
                     sep->as.string.len)) {
            items[count++] =
                make_string(vm, sv->as.string.chars + start, i - start);
            i += sep->as.string.len;
            start = i;
        } else {
            i++;
        }
    }
    items[count++] = make_string(vm, sv->as.string.chars + start, n - start);
    return make_list(vm, items, count);
}

static Value *bi_join(VM *vm, Value **args)
{
    const Value *sep = need_string(vm, args[0], "join");
    Value *xs;
    size_t n;
    size_t total = 0;
    size_t pos = 0;
    size_t i;
    char *buf;

    if (sep == NULL) {
        return NULL;
    }
    xs = need_list(vm, args[1], "join");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    for (i = 0; i < n; i++) {
        const Value *part = need_string(vm, xs->as.list.items[i], "join");
        if (part == NULL) {
            return NULL;
        }
        if (i > 0) {
            total += sep->as.string.len;
        }
        total += part->as.string.len;
    }
    buf = arena_alloc(&vm->arena, total + 1);
    for (i = 0; i < n; i++) {
        const Value *part = xs->as.list.items[i];
        size_t j;
        if (i > 0) {
            for (j = 0; j < sep->as.string.len; j++) {
                buf[pos++] = sep->as.string.chars[j];
            }
        }
        for (j = 0; j < part->as.string.len; j++) {
            buf[pos++] = part->as.string.chars[j];
        }
    }
    buf[pos] = '\0';
    return make_string(vm, buf, total);
}

static Value *bi_upper(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "upper");
    char *buf;
    size_t n;
    size_t i;

    if (sv == NULL) {
        return NULL;
    }
    n = sv->as.string.len;
    buf = arena_alloc(&vm->arena, n + 1);
    for (i = 0; i < n; i++) {
        buf[i] = (char)toupper((unsigned char)sv->as.string.chars[i]);
    }
    buf[n] = '\0';
    return make_string(vm, buf, n);
}

static Value *bi_lower(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "lower");
    char *buf;
    size_t n;
    size_t i;

    if (sv == NULL) {
        return NULL;
    }
    n = sv->as.string.len;
    buf = arena_alloc(&vm->arena, n + 1);
    for (i = 0; i < n; i++) {
        buf[i] = (char)tolower((unsigned char)sv->as.string.chars[i]);
    }
    buf[n] = '\0';
    return make_string(vm, buf, n);
}

static Value *bi_trim(VM *vm, Value **args)
{
    const Value *sv = need_string(vm, args[0], "trim");
    const char *s;
    size_t start = 0;
    size_t end;

    if (sv == NULL) {
        return NULL;
    }
    s = sv->as.string.chars;
    end = sv->as.string.len;
    while (start < end && isspace((unsigned char)s[start])) {
        start++;
    }
    while (end > start && isspace((unsigned char)s[end - 1])) {
        end--;
    }
    return make_string(vm, s + start, end - start);
}

/* -------------------------------------------------------------------------
 * Record and dict builtins
 * ---------------------------------------------------------------------- */

static Value *bi_with(VM *vm, Value **args)
{
    Value *patch;
    Value *rec;
    Field *out = NULL;
    size_t max;
    size_t count = 0;
    size_t i;
    size_t j;

    patch = need_record(vm, args[0], "with");
    if (patch == NULL) {
        return NULL;
    }
    rec = need_record(vm, args[1], "with");
    if (rec == NULL) {
        return NULL;
    }
    max = rec->as.record.len + patch->as.record.len;
    if (max > 0) {
        out = arena_alloc(&vm->arena, max * sizeof(*out));
    }
    for (i = 0; i < rec->as.record.len; i++) {
        out[count++] = rec->as.record.fields[i];
    }
    for (i = 0; i < patch->as.record.len; i++) {
        const Field *pf = &patch->as.record.fields[i];
        for (j = 0; j < count; j++) {
            if (str_eq(out[j].name, pf->name)) {
                break;
            }
        }
        if (j < count) {
            out[j].value = pf->value;
        } else {
            out[count++] = *pf;
        }
    }
    return make_record(vm, count > 0 ? out : NULL, count);
}

static Value *bi_put(VM *vm, Value **args)
{
    Value *key = args[0];
    Value *value = args[1];
    Value *d;
    size_t n;
    size_t idx;
    size_t i;
    size_t count = 0;
    DictEntry *out;

    if (!need_key(vm, key, "put")) {
        return NULL;
    }
    d = need_dict(vm, args[2], "put");
    if (d == NULL) {
        return NULL;
    }
    n = d->as.dict.len;
    idx = dict_find(d, key);
    out = arena_alloc(&vm->arena, (n + 1) * sizeof(*out));
    if (idx != NO_INDEX) {
        for (i = 0; i < n; i++) {
            out[count].key = d->as.dict.entries[i].key;
            out[count].value =
                i == idx ? value : d->as.dict.entries[i].value;
            count++;
        }
    } else {
        for (i = 0; i < n; i++) {
            out[count++] = d->as.dict.entries[i];
        }
        out[count].key = key;
        out[count].value = value;
        count++;
    }
    return make_dict(vm, out, count);
}

static Value *bi_get(VM *vm, Value **args)
{
    Value *d;
    size_t idx;

    if (!need_key(vm, args[0], "get")) {
        return NULL;
    }
    d = need_dict(vm, args[2], "get");
    if (d == NULL) {
        return NULL;
    }
    idx = dict_find(d, args[0]);
    if (idx == NO_INDEX) {
        return args[1];
    }
    return d->as.dict.entries[idx].value;
}

static Value *bi_has(VM *vm, Value **args)
{
    Value *d;
    size_t idx;

    if (!need_key(vm, args[0], "has")) {
        return NULL;
    }
    d = need_dict(vm, args[1], "has");
    if (d == NULL) {
        return NULL;
    }
    idx = dict_find(d, args[0]);
    return make_number(vm, idx == NO_INDEX ? 0.0 : 1.0);
}

static Value *bi_delete(VM *vm, Value **args)
{
    Value *d;
    size_t n;
    size_t i;
    size_t count = 0;
    DictEntry *out;

    if (!need_key(vm, args[0], "delete")) {
        return NULL;
    }
    d = need_dict(vm, args[1], "delete");
    if (d == NULL) {
        return NULL;
    }
    n = d->as.dict.len;
    if (n == 0) {
        return make_dict(vm, NULL, 0);
    }
    out = arena_alloc(&vm->arena, n * sizeof(*out));
    for (i = 0; i < n; i++) {
        if (!values_equal(d->as.dict.entries[i].key, args[0])) {
            out[count++] = d->as.dict.entries[i];
        }
    }
    return make_dict(vm, count > 0 ? out : NULL, count);
}

static Value *bi_items(VM *vm, Value **args)
{
    Value *d;
    Value **items = NULL;
    size_t n;
    size_t i;

    d = need_dict(vm, args[0], "items");
    if (d == NULL) {
        return NULL;
    }
    n = d->as.dict.len;
    if (n > 0) {
        items = arena_alloc(&vm->arena, n * sizeof(*items));
        for (i = 0; i < n; i++) {
            Field *fields = arena_alloc(&vm->arena, 2 * sizeof(*fields));
            fields[0].name = "key";
            fields[0].value = d->as.dict.entries[i].key;
            fields[1].name = "value";
            fields[1].value = d->as.dict.entries[i].value;
            items[i] = make_record(vm, fields, 2);
        }
    }
    return make_list(vm, items, n);
}

/* -------------------------------------------------------------------------
 * Numeric builtins
 * ---------------------------------------------------------------------- */

static Value *bi_abs(VM *vm, Value **args)
{
    double x;
    if (!need_number(vm, args[0], "abs", &x)) {
        return NULL;
    }
    return make_number(vm, fabs(x));
}

static Value *bi_min(VM *vm, Value **args)
{
    double a;
    double b;
    if (!need_number(vm, args[0], "min", &a) ||
        !need_number(vm, args[1], "min", &b)) {
        return NULL;
    }
    return make_number(vm, a < b ? a : b);
}

static Value *bi_max(VM *vm, Value **args)
{
    double a;
    double b;
    if (!need_number(vm, args[0], "max", &a) ||
        !need_number(vm, args[1], "max", &b)) {
        return NULL;
    }
    return make_number(vm, a > b ? a : b);
}

static Value *bi_not(VM *vm, Value **args)
{
    double x;
    if (!need_number(vm, args[0], "not", &x)) {
        return NULL;
    }
    return make_number(vm, x == 0.0 ? 1.0 : 0.0);
}

/* -------------------------------------------------------------------------
 * Globals, runner, and command-line entry
 * ---------------------------------------------------------------------- */

typedef struct {
    const char *name;
    size_t arity;
    BuiltinFn fn;
} BuiltinSpec;

static Value *bi_io_read_text(VM *vm, Value **args);
static Value *bi_io_write_text(VM *vm, Value **args);
static Value *bi_io_exists(VM *vm, Value **args);
static Value *bi_io_chmod(VM *vm, Value **args);
static Value *bi_io_mkdir(VM *vm, Value **args);
static Value *bi_io_read_stdin_text(VM *vm, Value **args);
static Value *bi_io_stdout(VM *vm, Value **args);
static Value *bi_io_stderr(VM *vm, Value **args);
static Value *bi_io_read_bytes(VM *vm, Value **args);
static Value *bi_io_write_bytes(VM *vm, Value **args);
static Value *bi_io_text_bytes(VM *vm, Value **args);
static Value *bi_io_native_runtime(VM *vm, Value **args);
static Value *bi_io_link_runtime(VM *vm, Value **args);
static Value *bi_io_native_compile(VM *vm, Value **args);
static Value *bi_io_native_compile_linked(VM *vm, Value **args);
static Value *bi_c_call_num(VM *vm, Value **args);
static Value *bi_c_call_int(VM *vm, Value **args);
static Value *bi_term_enter(VM *vm, Value **args);
static Value *bi_term_leave(VM *vm, Value **args);
static Value *bi_term_size(VM *vm, Value **args);
static Value *bi_term_key(VM *vm, Value **args);
static Value *bi_event_loop(VM *vm, Value **args);
static Value *bi_io_set_exit(VM *vm, Value **args);
static Value *bi_gov_malloc(VM *vm, Value **args);
static Value *bi_gov_free(VM *vm, Value **args);
static Value *bi_gov_thread_enter(VM *vm, Value **args);
static Value *bi_gov_thread_leave(VM *vm, Value **args);
static Value *bi_gov_malloc_limit(VM *vm, Value **args);
static Value *bi_gov_malloc_used(VM *vm, Value **args);
static Value *bi_gov_thread_limit(VM *vm, Value **args);
static Value *bi_gov_thread_active(VM *vm, Value **args);
static Value *bi_gov_hardened(VM *vm, Value **args);

static const BuiltinSpec BUILTIN_TABLE[] = {
    {"map", 2, bi_map},
    {"par_map", 2, bi_par_map},
    {"keep", 2, bi_keep},
    {"any", 2, bi_any},
    {"all", 2, bi_all},
    {"foldl", 3, bi_foldl},
    {"foldr", 3, bi_foldr},
    {"flatten", 1, bi_flatten},
    {"range", 1, bi_range},
    {"length", 1, bi_length},
    {"reverse", 1, bi_reverse},
    {"sort", 1, bi_sort},
    {"sort_by", 2, bi_sort_by},
    {"take", 2, bi_take},
    {"drop", 2, bi_drop},
    {"first", 2, bi_first},
    {"last", 2, bi_last},
    {"choose", 3, bi_choose},
    {"at", 3, bi_at},
    {"str", 1, bi_str},
    {"num", 1, bi_num},
    {"chars", 1, bi_chars},
    {"ord", 1, bi_ord},
    {"split", 2, bi_split},
    {"join", 2, bi_join},
    {"upper", 1, bi_upper},
    {"lower", 1, bi_lower},
    {"trim", 1, bi_trim},
    {"with", 2, bi_with},
    {"put", 3, bi_put},
    {"get", 3, bi_get},
    {"has", 2, bi_has},
    {"delete", 2, bi_delete},
    {"items", 1, bi_items},
    {"abs", 1, bi_abs},
    {"min", 2, bi_min},
    {"max", 2, bi_max},
    {"not", 1, bi_not},
    {"io_read_text", 3, bi_io_read_text},
    {"io_write_text", 3, bi_io_write_text},
    {"io_exists", 1, bi_io_exists},
    {"io_chmod", 3, bi_io_chmod},
    {"io_mkdir", 2, bi_io_mkdir},
    {"io_read_stdin_text", 1, bi_io_read_stdin_text},
    {"io_stdout", 2, bi_io_stdout},
    {"io_stderr", 2, bi_io_stderr},
    {"io_read_bytes", 2, bi_io_read_bytes},
    {"io_write_bytes", 3, bi_io_write_bytes},
    {"io_text_bytes", 2, bi_io_text_bytes},
    {"io_native_runtime", 1, bi_io_native_runtime},
    {"io_link_runtime", 3, bi_io_link_runtime},
    {"io_native_compile", 2, bi_io_native_compile},
    {"io_native_compile_linked", 4, bi_io_native_compile_linked},
    {"c_call_num", 2, bi_c_call_num},
    {"c_call_int", 2, bi_c_call_int},
    {"term_enter", 1, bi_term_enter},
    {"term_leave", 1, bi_term_leave},
    {"term_size", 1, bi_term_size},
    {"term_key", 1, bi_term_key},
    {"event_loop", 2, bi_event_loop},
    {"io_set_exit", 1, bi_io_set_exit},
    {"gov_malloc", 1, bi_gov_malloc},
    {"gov_alloc", 1, bi_gov_malloc},
    {"gov_free", 1, bi_gov_free},
    {"gov_release", 1, bi_gov_free},
    {"gov_thread_enter", 1, bi_gov_thread_enter},
    {"gov_thread_acquire", 1, bi_gov_thread_enter},
    {"gov_thread_leave", 1, bi_gov_thread_leave},
    {"gov_thread_release", 1, bi_gov_thread_leave},
    {"gov_malloc_limit", 1, bi_gov_malloc_limit},
    {"gov_malloc_used", 1, bi_gov_malloc_used},
    {"gov_thread_limit", 1, bi_gov_thread_limit},
    {"gov_thread_active", 1, bi_gov_thread_active},
    {"gov_hardened", 1, bi_gov_hardened}
};

static void make_globals(VM *vm)
{
    Env *env = NULL;
    size_t count = sizeof(BUILTIN_TABLE) / sizeof(BUILTIN_TABLE[0]);
    size_t i;
    Value **arg_items = NULL;

    if (vm->argc > 0) {
        arg_items = arena_alloc(&vm->arena,
                                (size_t)vm->argc * sizeof(*arg_items));
        for (i = 0; i < (size_t)vm->argc; i++) {
            arg_items[i] = make_string(vm, vm->argv[i], strlen(vm->argv[i]));
        }
    }
    env = env_new(vm, env, "args",
                  make_list(vm, arg_items, (size_t)vm->argc));
    env = env_new(vm, env, "arch", make_string(vm, RILL_ARCH, strlen(RILL_ARCH)));
    env = env_new(vm, env, "empty_dict", make_dict(vm, NULL, 0));
    for (i = 0; i < count; i++) {
        Value *fn = make_builtin(vm, BUILTIN_TABLE[i].name,
                                 BUILTIN_TABLE[i].arity, BUILTIN_TABLE[i].fn,
                                 NULL, 0);
        env = env_new(vm, env, BUILTIN_TABLE[i].name, fn);
    }
    vm->globals = env;
}

static void vm_init(VM *vm, int argc, char **argv)
{
    vm->arena.head = NULL;
    vm->globals = NULL;
    vm->failed = 0;
    vm->phase = "";
    vm->line = 0;
    vm->col = 0;
    vm->msg[0] = '\0';
    vm->argc = argc;
    vm->argv = argv;
    vm->exit_code = 0;
    vm->suppress_final = 0;
    vm->in_parallel_worker = 0;
    vm->source_path = NULL;
    vm->n_include_dirs = 0;
    vm->gov_malloc_limit = 0.0;
    vm->gov_malloc_used = 0.0;
    vm->gov_thread_limit = 0.0;
    vm->gov_thread_active = 0.0;
    vm->gov_hardened = 1.0;
    make_globals(vm);
}

static char *expand_includes_source(VM *vm, const char *source,
                                    const char *source_path, int depth,
                                    char *const *search, size_t nsearch);
static void c_scan_governor(VM *vm, const char *source);

static int run_source(VM *vm, const char *source)
{
    char *expanded;
    TokenVec tv;
    Parser parser;
    Program *prog;
    Env *env;
    size_t i;

    expanded = expand_includes_source(vm, source, vm->source_path, 0,
                                      vm->include_dirs,
                                      (size_t)vm->n_include_dirs);
    if (expanded == NULL) {
        return 0;
    }
    c_scan_governor(vm, expanded);
    tv = lex(vm, expanded);
    if (vm->failed) {
        free(tv.items);
        free(expanded);
        return 0;
    }
    parser.vm = vm;
    parser.tokens = tv.items;
    parser.len = tv.len;
    parser.pos = 0;
    prog = parse_program(&parser);
    free(tv.items);
    free(expanded);
    if (prog == NULL) {
        return 0;
    }

    env = vm->globals;
    for (i = 0; i < prog->ndefs; i++) {
        Value *value = eval(vm, prog->defs[i].expr, env);
        if (vm->failed) {
            return 0;
        }
        env = env_new(vm, env, prog->defs[i].name, value);
    }
    {
        Value *result = eval(vm, prog->result, env);
        char *text;
        if (vm->failed) {
            return 0;
        }
        if (!vm->suppress_final) {
            text = value_to_string(vm, result, 1);
            fputs(text, stdout);
            fputc('\n', stdout);
        }
    }
    return 1;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    size_t cap = 4096;
    size_t len = 0;
    char *buf;

    if (f == NULL) {
        return NULL;
    }
    buf = xmalloc(cap);
    for (;;) {
        int c = fgetc(f);
        if (c == EOF) {
            if (ferror(f)) {
                fclose(f);
                free(buf);
                return NULL;
            }
            break;
        }
        if (len + 1 >= cap) {
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
        buf[len++] = (char)c;
    }
    fclose(f);
    buf[len] = '\0';
    return buf;
}

/* Return a new path from a file base and a relative or absolute path. */
static char *c_join_path(const char *base, const char *rel)
{
    const char *last = NULL;
    size_t rlen = strlen(rel);
    char *out;
    size_t len;

    if (rel[0] == '/') {
        size_t k;
        out = xmalloc(rlen + 1);
        for (k = 0; k <= rlen; k++) {
            out[k] = rel[k];
        }
        return out;
    }
    if (base != NULL) {
        const char *cursor = base;
        while (*cursor != '\0') {
            if (*cursor == '/') {
                last = cursor;
            }
            cursor++;
        }
    }
    if (last != NULL) {
        size_t blen = (size_t)(last - base);
        len = blen + 1 + rlen + 1;
        out = xmalloc(len);
        snprintf(out, len, "%.*s/%s", (int)blen, base, rel);
    } else {
        len = rlen + 3;
        out = xmalloc(len);
        snprintf(out, len, "./%s", rel);
    }
    return out;
}

/* Return a new path from a search directory and a relative include name. */
static char *c_join_dir(const char *dir, const char *rel)
{
    size_t dlen = strlen(dir);
    size_t rlen = strlen(rel);
    size_t len = dlen + 1 + rlen + 1;
    char *out = xmalloc(len);
    snprintf(out, len, "%s/%s", dir, rel);
    return out;
}

/* Parse a top-level directive such as ?include = [a, b].  Items are
 * returned malloc'd.  Returns 1 when the line is a directive. */
static int c_parse_directive(const char *line, size_t p, size_t end,
                             const char *keyword, char ***out_items,
                             size_t *out_count)
{
    size_t kwlen = strlen(keyword);
    size_t q;
    size_t close;
    char **items = NULL;
    size_t count = 0;

    if (end - p < kwlen || !text_eq(line + p, kwlen, keyword)) {
        return 0;
    }
    q = p + kwlen;
    while (q < end && (line[q] == ' ' || line[q] == '\t')) {
        q++;
    }
    if (q >= end || line[q] != '=') {
        return 0;
    }
    q++;
    while (q < end && (line[q] == ' ' || line[q] == '\t')) {
        q++;
    }
    if (q >= end || line[q] != '[') {
        return 0;
    }
    close = q + 1;
    while (close < end && line[close] != ']') {
        close++;
    }
    if (close >= end) {
        return 0;
    }
    q++;
    while (q < close) {
        size_t item_start;
        size_t item_end;
        int quoted = 0;
        char *path;
        size_t plen = 0;
        size_t k;

        while (q < close &&
               (line[q] == ' ' || line[q] == '\t' || line[q] == ',')) {
            q++;
        }
        if (q >= close) {
            break;
        }
        if (line[q] == '"') {
            quoted = 1;
            q++;
            item_start = q;
            while (q < close && line[q] != '"') {
                if (line[q] == '\\' && q + 1 < close) {
                    q += 2;
                } else {
                    q++;
                }
            }
            item_end = q;
            if (q < close) {
                q++;
            }
        } else {
            item_start = q;
            while (q < close && line[q] != ',') {
                q++;
            }
            item_end = q;
            while (item_end > item_start &&
                   (line[item_end - 1] == ' ' ||
                    line[item_end - 1] == '\t' ||
                    line[item_end - 1] == '\r')) {
                item_end--;
            }
        }
        if (item_end <= item_start) {
            continue;
        }
        path = xmalloc(item_end - item_start + 1);
        for (k = item_start; k < item_end; k++) {
            char ch = line[k];
            if (quoted && ch == '\\' && k + 1 < item_end) {
                char esc = line[++k];
                ch = esc == 'n' ? '\n' : esc == 't' ? '\t' :
                     esc == 'r' ? '\r' : esc == 'e' ? '\x1b' : esc;
            }
            path[plen++] = ch;
        }
        path[plen] = '\0';
        items = xrealloc(items, (count + 1) * sizeof(char *));
        items[count++] = path;
    }
    *out_items = items;
    *out_count = count;
    return 1;
}

static void c_free_items(char **items, size_t count)
{
    size_t i;
    for (i = 0; i < count; i++) {
        free(items[i]);
    }
    free(items);
}

static void c_free_search(char **search, size_t nsearch, size_t own_start)
{
    size_t i;
    for (i = own_start; i < nsearch; i++) {
        free(search[i]);
    }
    free(search);
}

static int c_all_digits(const char *s, size_t len)
{
    size_t i;
    if (len == 0) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
    }
    return 1;
}

static void c_trim_span(const char *s, size_t *start, size_t *end)
{
    while (*start < *end &&
           (s[*start] == ' ' || s[*start] == '\t' || s[*start] == '\r')) {
        (*start)++;
    }
    while (*end > *start &&
           (s[*end - 1] == ' ' || s[*end - 1] == '\t' ||
            s[*end - 1] == '\r')) {
        (*end)--;
    }
}

/* Read a file, trying the source directory first and then search paths. */
static char *c_read_search_file(const char *source_path, const char *raw,
                                char *const *search, size_t nsearch,
                                char **out_path)
{
    char *resolved = c_join_path(source_path, raw);
    char *text = read_file(resolved);
    if (text == NULL && raw[0] != '/') {
        size_t d;
        for (d = 0; d < nsearch; d++) {
            char *candidate = c_join_dir(search[d], raw);
            text = read_file(candidate);
            if (text != NULL) {
                free(resolved);
                resolved = candidate;
                break;
            }
            free(candidate);
        }
    }
    *out_path = resolved;
    return text;
}

static int c_append_governor_file(VM *vm, StrBuf *out, const char *text,
                                  const char *path, int line_no)
{
    size_t n = strlen(text);
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        size_t end;
        size_t p;
        size_t eq;
        size_t k;
        size_t ls;
        size_t le;
        size_t rs;
        size_t re;
        const char *key = NULL;
        size_t keylen = 0;

        while (i < n && text[i] != '\n') {
            i++;
        }
        end = i;
        if (i < n && text[i] == '\n') {
            i++;
        }
        k = start;
        while (k < end && text[k] != '#') {
            k++;
        }
        end = k;
        p = start;
        c_trim_span(text, &p, &end);
        if (p >= end) {
            continue;
        }
        eq = p;
        while (eq < end && text[eq] != '=') {
            eq++;
        }
        if (eq >= end) {
            vm_error(vm, "syntax", line_no, 1,
                     "Invalid governor directive in '%s'.", path);
            return 0;
        }
        ls = p;
        le = eq;
        rs = eq + 1;
        re = end;
        c_trim_span(text, &ls, &le);
        c_trim_span(text, &rs, &re);
        if (ls < le && text[ls] == '?') {
            ls++;
            c_trim_span(text, &ls, &le);
        }
        if (!c_all_digits(text + rs, re - rs)) {
            vm_error(vm, "syntax", line_no, 1,
                     "Invalid governor directive in '%s'.", path);
            return 0;
        }
        if (le - ls == 12 && text_eq(text + ls, 12, "malloc_limit")) {
            key = "malloc_limit";
            keylen = 12;
        } else if (le - ls == 6 && text_eq(text + ls, 6, "malloc")) {
            key = "malloc_limit";
            keylen = 12;
        } else if (le - ls == 12 && text_eq(text + ls, 12, "thread_limit")) {
            key = "thread_limit";
            keylen = 12;
        } else if (le - ls == 7 && text_eq(text + ls, 7, "threads")) {
            key = "thread_limit";
            keylen = 12;
        } else if (le - ls == 6 && text_eq(text + ls, 6, "thread")) {
            key = "thread_limit";
            keylen = 12;
        } else if (le - ls == 8 && text_eq(text + ls, 8, "hardened")) {
            key = "hardened";
            keylen = 8;
        } else {
            vm_error(vm, "syntax", line_no, 1,
                     "Invalid governor directive in '%s'.", path);
            return 0;
        }
        if (keylen == 8 && !(re - rs == 1 &&
                             (text[rs] == '0' || text[rs] == '1'))) {
            vm_error(vm, "syntax", line_no, 1,
                     "Invalid governor hardened value in '%s'.", path);
            return 0;
        }
        sb_puts(out, "# rillgov: ");
        sb_puts(out, key);
        sb_putc(out, '=');
        sb_putn(out, text + rs, re - rs);
        sb_putc(out, '\n');
    }
    return 1;
}

/* Apply # rillgov: markers found in expanded source. */
static void c_scan_governor(VM *vm, const char *source)
{
    size_t n = strlen(source);
    size_t i = 0;
    while (i < n) {
        size_t start = i;
        size_t end;
        size_t p;
        size_t eq;
        size_t ls;
        size_t le;
        size_t rs;
        size_t re;
        double value = 0.0;
        size_t k;

        while (i < n && source[i] != '\n') {
            i++;
        }
        end = i;
        if (i < n && source[i] == '\n') {
            i++;
        }
        p = start;
        c_trim_span(source, &p, &end);
        if (end - p < 10 || !text_eq(source + p, 10, "# rillgov:")) {
            continue;
        }
        p += 10;
        c_trim_span(source, &p, &end);
        eq = p;
        while (eq < end && source[eq] != '=') {
            eq++;
        }
        if (eq >= end) {
            continue;
        }
        ls = p;
        le = eq;
        rs = eq + 1;
        re = end;
        c_trim_span(source, &ls, &le);
        c_trim_span(source, &rs, &re);
        if (!c_all_digits(source + rs, re - rs)) {
            continue;
        }
        for (k = rs; k < re; k++) {
            value = value * 10.0 + (double)(source[k] - '0');
        }
        if ((le - ls == 12 && text_eq(source + ls, 12, "malloc_limit")) ||
            (le - ls == 6 && text_eq(source + ls, 6, "malloc"))) {
            if (value > 0.0 &&
                (vm->gov_malloc_limit == 0.0 ||
                 value < vm->gov_malloc_limit)) {
                vm->gov_malloc_limit = value;
            }
        } else if ((le - ls == 12 &&
                    text_eq(source + ls, 12, "thread_limit")) ||
                   (le - ls == 7 && text_eq(source + ls, 7, "threads")) ||
                   (le - ls == 6 && text_eq(source + ls, 6, "thread"))) {
            if (value > 0.0 &&
                (vm->gov_thread_limit == 0.0 ||
                 value < vm->gov_thread_limit)) {
                vm->gov_thread_limit = value;
            }
        } else if (le - ls == 8 && text_eq(source + ls, 8, "hardened")) {
            vm->gov_hardened = value != 0.0 ? 1.0 : 0.0;
        }
    }
}

/* Expand top-level ?include, ?include_path, and ?governor directives. */
static char *expand_includes_source(VM *vm, const char *source,
                                    const char *source_path, int depth,
                                    char *const *search, size_t nsearch)
{
    StrBuf out = {NULL, 0, 0};
    size_t n = strlen(source);
    size_t i = 0;
    int line_no = 1;
    size_t own_start = nsearch;
    size_t local_n = nsearch;
    char **local_search = NULL;

    if (depth > 64) {
        vm_error(vm, "syntax", 1, 1,
                 "Include cycle or nesting is too deep.");
        return NULL;
    }
    if (local_n > 0) {
        size_t k;
        local_search = xmalloc(local_n * sizeof(char *));
        for (k = 0; k < local_n; k++) {
            local_search[k] = search[k];
        }
    }
    while (i < n) {
        size_t start = i;
        size_t end;
        int has_nl = 0;
        size_t p;
        int is_directive = 0;
        char **items = NULL;
        size_t count = 0;

        while (i < n && source[i] != '\n') {
            i++;
        }
        end = i;
        if (i < n && source[i] == '\n') {
            i++;
            has_nl = 1;
        }
        p = start;
        while (p < end && (source[p] == ' ' || source[p] == '\t')) {
            p++;
        }
        if (c_parse_directive(source, p, end, "?include_path",
                              &items, &count)) {
            size_t k;
            char **grown = xmalloc((local_n + count) * sizeof(char *));
            for (k = 0; k < local_n; k++) {
                grown[k] = local_search[k];
            }
            for (k = 0; k < count; k++) {
                grown[local_n + k] = c_join_path(source_path, items[k]);
            }
            free(local_search);
            local_search = grown;
            local_n += count;
            c_free_items(items, count);
            is_directive = 1;
        } else if (c_parse_directive(source, p, end, "?governor",
                                     &items, &count)) {
            size_t k;
            for (k = 0; k < count; k++) {
                char *resolved = NULL;
                char *text = c_read_search_file(source_path, items[k],
                                                local_search, local_n,
                                                &resolved);
                if (text == NULL) {
                    vm_error(vm, "syntax", line_no, 1,
                             "Cannot include governor '%s'.", resolved);
                    free(resolved);
                    c_free_items(items, count);
                    c_free_search(local_search, local_n, own_start);
                    free(out.data);
                    return NULL;
                }
                if (!c_append_governor_file(vm, &out, text, resolved,
                                            line_no)) {
                    free(text);
                    free(resolved);
                    c_free_items(items, count);
                    c_free_search(local_search, local_n, own_start);
                    free(out.data);
                    return NULL;
                }
                free(text);
                free(resolved);
            }
            c_free_items(items, count);
            is_directive = 1;
        } else if (c_parse_directive(source, p, end, "?include",
                                     &items, &count)) {
            size_t k;
            for (k = 0; k < count; k++) {
                char *raw = items[k];
                char *resolved = c_join_path(source_path, raw);
                char *included = read_file(resolved);
                char *more;
                if (included == NULL && raw[0] != '/') {
                    size_t d;
                    for (d = 0; d < local_n; d++) {
                        char *candidate = c_join_dir(local_search[d], raw);
                        included = read_file(candidate);
                        if (included != NULL) {
                            free(resolved);
                            resolved = candidate;
                            break;
                        }
                        free(candidate);
                    }
                }
                if (included == NULL) {
                    vm_error(vm, "syntax", line_no, 1,
                             "Cannot include '%s'.", resolved);
                    free(resolved);
                    c_free_items(items, count);
                    c_free_search(local_search, local_n, own_start);
                    free(out.data);
                    return NULL;
                }
                more = expand_includes_source(vm, included, resolved,
                                              depth + 1, local_search,
                                              local_n);
                free(included);
                free(resolved);
                if (more == NULL) {
                    c_free_items(items, count);
                    c_free_search(local_search, local_n, own_start);
                    free(out.data);
                    return NULL;
                }
                sb_puts(&out, more);
                if (more[0] != '\0' && more[strlen(more) - 1] != '\n') {
                    sb_putc(&out, '\n');
                }
                free(more);
            }
            c_free_items(items, count);
            is_directive = 1;
        }
        if (!is_directive) {
            sb_putn(&out, source + start, end - start);
            if (has_nl) {
                sb_putc(&out, '\n');
            }
        }
        line_no++;
    }
    c_free_search(local_search, local_n, own_start);
    sb_reserve(&out, 1);
    out.data[out.len] = '\0';
    return out.data;
}

#define RILL_NATIVE_MARKER "\nRILL_NATIVE_SOURCE_V1\n"
#define RILL_NATIVE_MARKER_LEN (sizeof(RILL_NATIVE_MARKER) - 1)
#define RILL_NATIVE_CSRC_MARKER "\nRILL_NATIVE_CSRC_V1\n"
#define RILL_NATIVE_CSRC_MARKER_LEN (sizeof(RILL_NATIVE_CSRC_MARKER) - 1)
#define RILL_NATIVE_BANNED_MARKER "\nRILL_NATIVE_BANNED_V1\n"
#define RILL_NATIVE_BANNED_MARKER_LEN (sizeof(RILL_NATIVE_BANNED_MARKER) - 1)

static unsigned char *read_stream_all(FILE *f, size_t *out_len)
{
    size_t cap = 4096;
    size_t len = 0;
    unsigned char *buf = xmalloc(cap + 1);
    int c;

    for (;;) {
        c = fgetc(f);
        if (c == EOF) {
            break;
        }
        if (len + 1 >= cap) {
            cap *= 2;
            buf = xrealloc(buf, cap + 1);
        }
        buf[len++] = (unsigned char)c;
    }
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static unsigned char *read_file_bytes(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;

    if (f == NULL) {
        return NULL;
    }
    buf = read_stream_all(f, out_len);
    fclose(f);
    return buf;
}

#ifdef RILL_NATIVE_RUNTIME
/* Find the last marker.  The marker text is also a string constant in this
 * executable, so the appended source starts after the last occurrence. */
static size_t find_marker_from_end(const unsigned char *data, size_t len,
                                   const char *marker, size_t mlen)
{
    size_t i;
    size_t j;

    if (len < mlen) {
        return NO_INDEX;
    }
    i = len - mlen + 1;
    while (i > 0) {
        i--;
        for (j = 0; j < mlen; j++) {
            if (data[i + j] != (unsigned char)marker[j]) {
                break;
            }
        }
        if (j == mlen) {
            return i;
        }
    }
    return NO_INDEX;
}
#endif

static Value *bytes_to_list(VM *vm, const unsigned char *data, size_t len)
{
    Value **items = NULL;
    size_t i;

    if (len > 0) {
        items = arena_alloc(&vm->arena, len * sizeof(*items));
        for (i = 0; i < len; i++) {
            items[i] = make_number(vm, (double)data[i]);
        }
    }
    return make_list(vm, items, len);
}

static Value *bi_io_read_text(VM *vm, Value **args)
{
    double flag;
    const Value *path;
    const Value *def;
    unsigned char *data;
    size_t len = 0;
    Value *out;

    if (!need_number(vm, args[0], "io_read_text", &flag) ||
        (path = need_string(vm, args[1], "io_read_text")) == NULL ||
        (def = need_string(vm, args[2], "io_read_text")) == NULL) {
        return NULL;
    }
    if (flag == 0.0) {
        return (Value *)def;
    }
    data = read_file_bytes(path->as.string.chars, &len);
    if (data == NULL) {
        return (Value *)def;
    }
    out = make_string(vm, (const char *)data, len);
    free(data);
    return out;
}

static Value *bi_io_write_text(VM *vm, Value **args)
{
    double flag;
    const Value *path;
    const Value *text;
    FILE *f;
    int ok = 0;

    if (!need_number(vm, args[0], "io_write_text", &flag) ||
        (path = need_string(vm, args[1], "io_write_text")) == NULL ||
        (text = need_string(vm, args[2], "io_write_text")) == NULL) {
        return NULL;
    }
    if (flag != 0.0) {
        f = fopen(path->as.string.chars, "wb");
        if (f != NULL) {
            if (fwrite(text->as.string.chars, 1, text->as.string.len, f) ==
                text->as.string.len) {
                ok = 1;
            }
            if (fclose(f) != 0) {
                ok = 0;
            }
        }
    }
    return make_number(vm, ok ? 1.0 : 0.0);
}

static Value *bi_io_exists(VM *vm, Value **args)
{
    const Value *path;
    FILE *f;
    int exists = 0;

    path = need_string(vm, args[0], "io_exists");
    if (path == NULL) {
        return NULL;
    }
    f = fopen(path->as.string.chars, "rb");
    if (f != NULL) {
        exists = 1;
        fclose(f);
    }
    return make_number(vm, exists ? 1.0 : 0.0);
}

static Value *bi_io_chmod(VM *vm, Value **args)
{
    double flag;
    const Value *path;
    long long mode = 0;
    int ok = 0;

    if (!need_number(vm, args[0], "io_chmod", &flag) ||
        (path = need_string(vm, args[1], "io_chmod")) == NULL ||
        !need_int(vm, args[2], "io_chmod", &mode)) {
        return NULL;
    }
    if (flag != 0.0) {
        ok = chmod(path->as.string.chars, (unsigned int)mode) == 0;
    }
    return make_number(vm, ok ? 1.0 : 0.0);
}

static Value *bi_io_mkdir(VM *vm, Value **args)
{
    double flag;
    const Value *path;
    int ok = 0;

    if (!need_number(vm, args[0], "io_mkdir", &flag) ||
        (path = need_string(vm, args[1], "io_mkdir")) == NULL) {
        return NULL;
    }
    if (flag != 0.0) {
        ok = mkdir(path->as.string.chars, 0755) == 0 || errno == EEXIST;
    }
    return make_number(vm, ok ? 1.0 : 0.0);
}

static Value *bi_io_read_stdin_text(VM *vm, Value **args)
{
    double flag;
    unsigned char *data;
    size_t len = 0;
    Value *out;

    if (!need_number(vm, args[0], "io_read_stdin_text", &flag)) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_string(vm, "", 0);
    }
    data = read_stream_all(stdin, &len);
    out = make_string(vm, (const char *)data, len);
    free(data);
    return out;
}

static Value *bi_io_stdout(VM *vm, Value **args)
{
    double flag;
    const Value *text;

    if (!need_number(vm, args[0], "io_stdout", &flag) ||
        (text = need_string(vm, args[1], "io_stdout")) == NULL) {
        return NULL;
    }
    if (flag != 0.0 && text->as.string.len > 0) {
        fwrite(text->as.string.chars, 1, text->as.string.len, stdout);
        fflush(stdout);
    }
    return make_number(vm, 0.0);
}

static Value *bi_io_stderr(VM *vm, Value **args)
{
    double flag;
    const Value *text;

    if (!need_number(vm, args[0], "io_stderr", &flag) ||
        (text = need_string(vm, args[1], "io_stderr")) == NULL) {
        return NULL;
    }
    if (flag != 0.0 && text->as.string.len > 0) {
        fwrite(text->as.string.chars, 1, text->as.string.len, stderr);
        fflush(stderr);
    }
    return make_number(vm, 0.0);
}

static Value *bi_io_read_bytes(VM *vm, Value **args)
{
    double flag;
    const Value *source;
    unsigned char *data;
    size_t len = 0;
    Value *out;

    if (!need_number(vm, args[0], "io_read_bytes", &flag) ||
        (source = need_string(vm, args[1], "io_read_bytes")) == NULL) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    if (str_eq(source->as.string.chars, "-")) {
        data = read_stream_all(stdin, &len);
    } else {
        data = read_file_bytes(source->as.string.chars, &len);
        if (data == NULL) {
            vm_error(vm, "runtime", 0, 0, "cannot read %s",
                     source->as.string.chars);
            return NULL;
        }
    }
    out = bytes_to_list(vm, data, len);
    free(data);
    return out;
}

static Value *bi_io_write_bytes(VM *vm, Value **args)
{
    double flag;
    const Value *target;
    Value *data;
    unsigned char *bytes = NULL;
    size_t len;
    size_t i;
    long long b = 0;
    int ok = 0;
    FILE *f;

    if (!need_number(vm, args[0], "io_write_bytes", &flag) ||
        (target = need_string(vm, args[1], "io_write_bytes")) == NULL) {
        return NULL;
    }
    data = need_list(vm, args[2], "io_write_bytes");
    if (data == NULL) {
        return NULL;
    }
    len = data->as.list.len;
    if (flag == 0.0) {
        return make_number(vm, 0.0);
    }
    if (len > 0) {
        bytes = xmalloc(len);
    }
    for (i = 0; i < len; i++) {
        if (!need_int(vm, data->as.list.items[i], "io_write_bytes", &b)) {
            free(bytes);
            return NULL;
        }
        if (b < 0 || b > 255) {
            free(bytes);
            vm_error(vm, "runtime", 0, 0,
                     "io_write_bytes needs bytes in the range 0 to 255.");
            return NULL;
        }
        bytes[i] = (unsigned char)b;
    }
    if (str_eq(target->as.string.chars, "-")) {
        if (fwrite(bytes, 1, len, stdout) == len) {
            ok = 1;
        }
        fflush(stdout);
    } else {
        f = fopen(target->as.string.chars, "wb");
        if (f != NULL) {
            if (fwrite(bytes, 1, len, f) == len) {
                ok = 1;
            }
            if (fclose(f) != 0) {
                ok = 0;
            }
        }
    }
    free(bytes);
    return make_number(vm, ok ? 1.0 : 0.0);
}

static Value *bi_io_text_bytes(VM *vm, Value **args)
{
    double flag;
    const Value *text;

    if (!need_number(vm, args[0], "io_text_bytes", &flag) ||
        (text = need_string(vm, args[1], "io_text_bytes")) == NULL) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    return bytes_to_list(vm, (const unsigned char *)text->as.string.chars,
                         text->as.string.len);
}

static Value *bi_io_native_runtime(VM *vm, Value **args)
{
    double flag;
#ifndef RILL_NATIVE_RUNTIME
    if (!need_number(vm, args[0], "io_native_runtime", &flag)) {
        return NULL;
    }
    (void)flag;
    return make_list(vm, NULL, 0);
#else
    unsigned char *data;
    size_t len = 0;
    size_t at;
    Value *out;

    if (!need_number(vm, args[0], "io_native_runtime", &flag)) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    data = read_file_bytes("/proc/self/exe", &len);
    if (data == NULL) {
        return make_list(vm, NULL, 0);
    }
    at = find_marker_from_end(data, len, RILL_NATIVE_MARKER,
                              RILL_NATIVE_MARKER_LEN);
    if (at == NO_INDEX) {
        at = len;
    }
    out = bytes_to_list(vm, data, at);
    free(data);
    return out;
#endif
}

#ifdef RILL_NATIVE_RUNTIME
static int write_bytes_file(const char *path, const unsigned char *data,
                            size_t len)
{
    FILE *f = fopen(path, "wb");
    int ok;

    if (f == NULL) {
        return 0;
    }
    ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) {
        ok = 0;
    }
    return ok;
}

static int spawn_wait(char **argv)
{
    pid_t pid;
    int status = 0;

    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) {
        return 0;
    }
    if (waitpid(pid, &status, 0) < 0) {
        return 0;
    }
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}
#endif

static Value *bi_io_link_runtime(VM *vm, Value **args)
{
    double flag;
    double cxx;
    Value *libs;
#ifndef RILL_NATIVE_RUNTIME
    if (!need_number(vm, args[0], "io_link_runtime", &flag) ||
        (libs = need_list(vm, args[1], "io_link_runtime")) == NULL ||
        !need_number(vm, args[2], "io_link_runtime", &cxx)) {
        return NULL;
    }
    (void)flag;
    (void)cxx;
    (void)libs;
    return make_list(vm, NULL, 0);
#else
    unsigned char *data;
    unsigned char *exe_data = NULL;
    unsigned char *out_data;
    size_t len = 0;
    size_t exe_len = 0;
    size_t src_at;
    size_t ban_at;
    size_t cs_at;
    size_t csrc_start;
    size_t csrc_len;
    size_t banned_start;
    size_t banned_len;
    size_t end_at;
    size_t total;
    size_t i;
    char dir[128];
    char csrc_path[192];
    char banned_path[192];
    char obj_path[192];
    char exe_path[192];
    char **compile_argv;
    char **link_argv;
    const char *lib_prefix = "-l";
    const char *linker;
    Value *out;

    if (!need_number(vm, args[0], "io_link_runtime", &flag) ||
        (libs = need_list(vm, args[1], "io_link_runtime")) == NULL ||
        !need_number(vm, args[2], "io_link_runtime", &cxx)) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    data = read_file_bytes("/proc/self/exe", &len);
    if (data == NULL) {
        return make_list(vm, NULL, 0);
    }
    {
        size_t tail_start;
        size_t core_span;
        if (len >= 16 && rd_u64(data + len - 8) == 0x52494C4C4E415431ULL) {
            size_t core_start = (size_t)rd_u64(data + len - 16);
            end_at = len - 16;
            if (core_start >= end_at) {
                free(data);
                return make_list(vm, NULL, 0);
            }
            core_span = elf_file_span(data + core_start, end_at - core_start);
            if (core_span == 0 || core_start + core_span > end_at) {
                free(data);
                return make_list(vm, NULL, 0);
            }
            tail_start = core_start + core_span;
        } else {
            core_span = elf_file_span(data, len);
            if (core_span == 0 || core_span > len) {
                free(data);
                return make_list(vm, NULL, 0);
            }
            tail_start = core_span;
            src_at = find_marker_bytes(data + tail_start, len - tail_start,
                                       RILL_NATIVE_MARKER,
                                       RILL_NATIVE_MARKER_LEN);
            if (src_at != NO_INDEX) {
                end_at = tail_start + src_at;
            } else {
                end_at = len;
            }
        }
        src_at = find_marker_bytes(data + tail_start, end_at - tail_start,
                                   RILL_NATIVE_CSRC_MARKER,
                                   RILL_NATIVE_CSRC_MARKER_LEN);
        if (src_at == NO_INDEX) {
            free(data);
            return make_list(vm, NULL, 0);
        }
        cs_at = tail_start + src_at;
        src_at = find_marker_bytes(data + cs_at, end_at - cs_at,
                                   RILL_NATIVE_BANNED_MARKER,
                                   RILL_NATIVE_BANNED_MARKER_LEN);
        if (src_at == NO_INDEX) {
            free(data);
            return make_list(vm, NULL, 0);
        }
        ban_at = cs_at + src_at;
    }
    csrc_start = cs_at + RILL_NATIVE_CSRC_MARKER_LEN;
    csrc_len = ban_at - csrc_start;
    banned_start = ban_at + RILL_NATIVE_BANNED_MARKER_LEN;
    banned_len = end_at - banned_start;
    snprintf(dir, sizeof(dir), "/tmp/rill-link-%ld", (long)getpid());
    snprintf(csrc_path, sizeof(csrc_path), "%s/rill.c", dir);
    snprintf(banned_path, sizeof(banned_path), "%s/banned.h", dir);
    snprintf(obj_path, sizeof(obj_path), "%s/runtime.o", dir);
    snprintf(exe_path, sizeof(exe_path), "%s/runtime", dir);
    if (mkdir(dir, 0700) != 0 ||
        !write_bytes_file(csrc_path, data + csrc_start, csrc_len) ||
        !write_bytes_file(banned_path, data + banned_start, banned_len)) {
        free(data);
        return make_list(vm, NULL, 0);
    }
    compile_argv = arena_alloc(&vm->arena, 13 * sizeof(*compile_argv));
    compile_argv[0] = "cc";
    compile_argv[1] = "-std=c11";
    compile_argv[2] = "-O2";
    compile_argv[3] = "-march=native";
    compile_argv[4] = "-DRILL_NATIVE_RUNTIME";
    compile_argv[5] = "-pthread";
    compile_argv[6] = "-I";
    compile_argv[7] = dir;
    compile_argv[8] = "-c";
    compile_argv[9] = csrc_path;
    compile_argv[10] = "-o";
    compile_argv[11] = obj_path;
    compile_argv[12] = NULL;
    if (!spawn_wait(compile_argv)) {
        (void)unlink(csrc_path);
        (void)unlink(banned_path);
        (void)rmdir(dir);
        free(data);
        return make_list(vm, NULL, 0);
    }
    linker = cxx != 0.0 ? "c++" : "cc";
    link_argv = arena_alloc(&vm->arena,
                            (libs->as.list.len + 13) * sizeof(*link_argv));
    i = 0;
    link_argv[i++] = (char *)linker;
    link_argv[i++] = "-o";
    link_argv[i++] = exe_path;
    link_argv[i++] = obj_path;
    link_argv[i++] = "-lm";
    link_argv[i++] = "-ldl";
    link_argv[i++] = "-pthread";
    link_argv[i++] = "-rdynamic";
    link_argv[i++] = "-no-pie";
    for (total = 0; total < libs->as.list.len; total++) {
        const Value *lib = need_string(vm, libs->as.list.items[total],
                                       "io_link_runtime");
        size_t j;
        char *arg;
        int path_like = 0;
        if (lib == NULL) {
            free(data);
            return NULL;
        }
        for (j = 0; j < lib->as.string.len; j++) {
            if (lib->as.string.chars[j] == '/') {
                path_like = 1;
            }
        }
        if (path_like) {
            arg = arena_alloc(&vm->arena, lib->as.string.len + 1);
            for (j = 0; j < lib->as.string.len; j++) {
                arg[j] = lib->as.string.chars[j];
            }
            arg[lib->as.string.len] = '\0';
        } else {
            arg = arena_alloc(&vm->arena, lib->as.string.len + 3);
            arg[0] = lib_prefix[0];
            arg[1] = lib_prefix[1];
            for (j = 0; j < lib->as.string.len; j++) {
                arg[j + 2] = lib->as.string.chars[j];
            }
            arg[lib->as.string.len + 2] = '\0';
        }
        link_argv[i++] = arg;
    }
    link_argv[i] = NULL;
    if (!spawn_wait(link_argv)) {
        (void)unlink(csrc_path);
        (void)unlink(banned_path);
        (void)unlink(obj_path);
        (void)unlink(exe_path);
        (void)rmdir(dir);
        free(data);
        return make_list(vm, NULL, 0);
    }
    exe_data = read_file_bytes(exe_path, &exe_len);
    if (exe_data == NULL) {
        (void)unlink(csrc_path);
        (void)unlink(banned_path);
        (void)unlink(obj_path);
        (void)unlink(exe_path);
        (void)rmdir(dir);
        free(data);
        return make_list(vm, NULL, 0);
    }
    total = exe_len + RILL_NATIVE_CSRC_MARKER_LEN + csrc_len
        + RILL_NATIVE_BANNED_MARKER_LEN + banned_len;
    out_data = xmalloc(total);
    i = 0;
    {
        size_t k;
        for (k = 0; k < exe_len; k++) {
            out_data[i++] = exe_data[k];
        }
        for (k = 0; k < RILL_NATIVE_CSRC_MARKER_LEN; k++) {
            out_data[i++] = (unsigned char)RILL_NATIVE_CSRC_MARKER[k];
        }
        for (k = 0; k < csrc_len; k++) {
            out_data[i++] = data[csrc_start + k];
        }
        for (k = 0; k < RILL_NATIVE_BANNED_MARKER_LEN; k++) {
            out_data[i++] = (unsigned char)RILL_NATIVE_BANNED_MARKER[k];
        }
        for (k = 0; k < banned_len; k++) {
            out_data[i++] = data[banned_start + k];
        }
    }
    out = bytes_to_list(vm, out_data, total);
    free(out_data);
    free(exe_data);
    free(data);
    (void)unlink(csrc_path);
    (void)unlink(banned_path);
    (void)unlink(obj_path);
    (void)unlink(exe_path);
    (void)rmdir(dir);
    return out;
#endif
}

static void *lookup_c_symbol(const char *name)
{
    static const char *LIBS[] = {
        "libm.so.6", "libc.so.6", "libstdc++.so.6",
        "libncursesw.so.6", "libncurses.so.6", "libtinfo.so.6"
    };
    void *sym = dlsym(RTLD_DEFAULT, name);
    size_t i;

    if (sym != NULL) {
        return sym;
    }
    for (i = 0; i < sizeof(LIBS) / sizeof(LIBS[0]); i++) {
        (void)dlopen(LIBS[i], RTLD_NOW | RTLD_GLOBAL);
    }
    return dlsym(RTLD_DEFAULT, name);
}

static Value *bi_c_call_num(VM *vm, Value **args)
{
    const Value *name;
    Value *xs;
    double vals[8];
    size_t n;
    size_t i;
    void *sym;
    union {
        void *p;
        double (*f0)(void);
        double (*f1)(double);
        double (*f2)(double, double);
        double (*f3)(double, double, double);
        double (*f4)(double, double, double, double);
        double (*f5)(double, double, double, double, double);
        double (*f6)(double, double, double, double, double, double);
        double (*f7)(double, double, double, double, double, double, double);
        double (*f8)(double, double, double, double, double, double, double, double);
    } fn;
    double result = 0.0;

    name = need_string(vm, args[0], "c_call_num");
    if (name == NULL) {
        return NULL;
    }
    xs = need_list(vm, args[1], "c_call_num");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n > 8) {
        vm_error(vm, "runtime", 0, 0,
                 "c_call_num supports at most 8 arguments.");
        return NULL;
    }
    for (i = 0; i < n; i++) {
        if (!need_number(vm, xs->as.list.items[i], "c_call_num", &vals[i])) {
            return NULL;
        }
    }
    sym = lookup_c_symbol(name->as.string.chars);
    if (sym == NULL) {
        vm_error(vm, "runtime", 0, 0, "unknown C function '%s'.",
                 name->as.string.chars);
        return NULL;
    }
    fn.p = sym;
    if (n == 0) {
        result = fn.f0();
    } else if (n == 1) {
        result = fn.f1(vals[0]);
    } else if (n == 2) {
        result = fn.f2(vals[0], vals[1]);
    } else if (n == 3) {
        result = fn.f3(vals[0], vals[1], vals[2]);
    } else if (n == 4) {
        result = fn.f4(vals[0], vals[1], vals[2], vals[3]);
    } else if (n == 5) {
        result = fn.f5(vals[0], vals[1], vals[2], vals[3], vals[4]);
    } else if (n == 6) {
        result = fn.f6(vals[0], vals[1], vals[2], vals[3], vals[4], vals[5]);
    } else if (n == 7) {
        result = fn.f7(vals[0], vals[1], vals[2], vals[3], vals[4], vals[5],
                       vals[6]);
    } else {
        result = fn.f8(vals[0], vals[1], vals[2], vals[3], vals[4], vals[5],
                       vals[6], vals[7]);
    }
    return make_number(vm, result);
}

static Value *bi_c_call_int(VM *vm, Value **args)
{
    const Value *name;
    Value *xs;
    long vals[6];
    size_t n;
    size_t i;
    void *sym;
    union {
        void *p;
        long (*f0)(void);
        long (*f1)(long);
        long (*f2)(long, long);
        long (*f3)(long, long, long);
        long (*f4)(long, long, long, long);
        long (*f5)(long, long, long, long, long);
        long (*f6)(long, long, long, long, long, long);
    } fn;
    long result = 0;

    name = need_string(vm, args[0], "c_call_int");
    if (name == NULL) {
        return NULL;
    }
    xs = need_list(vm, args[1], "c_call_int");
    if (xs == NULL) {
        return NULL;
    }
    n = xs->as.list.len;
    if (n > 6) {
        vm_error(vm, "runtime", 0, 0,
                 "c_call_int supports at most 6 arguments.");
        return NULL;
    }
    for (i = 0; i < n; i++) {
        Value *item = xs->as.list.items[i];
        if (item->kind == VAL_NUMBER) {
            vals[i] = (long)item->as.number;
        } else if (item->kind == VAL_STRING) {
            char *copy = arena_alloc(&vm->arena, item->as.string.len + 1);
            size_t k;
            for (k = 0; k < item->as.string.len; k++) {
                copy[k] = item->as.string.chars[k];
            }
            copy[item->as.string.len] = '\0';
            vals[i] = (long)(size_t)copy;
        } else {
            vm_error(vm, "runtime", 0, 0,
                     "c_call_int needs numbers or strings.");
            return NULL;
        }
    }
    sym = lookup_c_symbol(name->as.string.chars);
    if (sym == NULL) {
        vm_error(vm, "runtime", 0, 0, "unknown C function '%s'.",
                 name->as.string.chars);
        return NULL;
    }
    fn.p = sym;
    if (n == 0) {
        result = fn.f0();
    } else if (n == 1) {
        result = fn.f1(vals[0]);
    } else if (n == 2) {
        result = fn.f2(vals[0], vals[1]);
    } else if (n == 3) {
        result = fn.f3(vals[0], vals[1], vals[2]);
    } else if (n == 4) {
        result = fn.f4(vals[0], vals[1], vals[2], vals[3]);
    } else if (n == 5) {
        result = fn.f5(vals[0], vals[1], vals[2], vals[3], vals[4]);
    } else {
        result = fn.f6(vals[0], vals[1], vals[2], vals[3], vals[4], vals[5]);
    }
    return make_number(vm, (double)result);
}

/* -------------------------------------------------------------------------
 * Native terminal builtins
 * ---------------------------------------------------------------------- */

static int g_term_active = 0;
static struct termios g_term_old;
static int g_term_rows = 24;
static int g_term_cols = 80;

static void term_get_size(int *rows, int *cols)
{
    struct winsize ws;
    int r = 24;
    int c = 80;

    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        r = (int)ws.ws_row;
        c = (int)ws.ws_col;
    }
    if (r < 4) {
        r = 4;
    }
    if (c < 20) {
        c = 20;
    }
    *rows = r;
    *cols = c;
}

static int term_read_byte(int ms, unsigned char *out)
{
    fd_set set;
    struct timeval tv;
    int ready;
    ssize_t n;

    FD_ZERO(&set);
    FD_SET(0, &set);
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (long)(ms % 1000) * 1000;
    ready = select(1, &set, NULL, NULL, &tv);
    if (ready <= 0) {
        return 0;
    }
    do {
        n = read(0, out, 1);
    } while (n < 0 && errno == EINTR);
    if (n == 1) {
        return 1;
    }
    if (n == 0) {
        return -1;
    }
    return 0;
}

static void term_write(const char *text)
{
    fwrite(text, 1, strlen(text), stdout);
    fflush(stdout);
}

static Value *bi_term_enter(VM *vm, Value **args)
{
    double flag;
    struct termios raw;

    if (!need_number(vm, args[0], "term_enter", &flag)) {
        return NULL;
    }
    if (flag == 0.0 || g_term_active) {
        return make_number(vm, 0.0);
    }
    if (!isatty(0) || !isatty(1)) {
        vm_error(vm, "runtime", 0, 0,
                 "standard input and output must be a terminal.");
        return NULL;
    }
    if (tcgetattr(0, &g_term_old) != 0) {
        vm_error(vm, "runtime", 0, 0, "cannot read terminal mode.");
        return NULL;
    }
    raw = g_term_old;
    raw.c_iflag &= (tcflag_t)~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= (tcflag_t)~(OPOST);
    raw.c_cflag |= (tcflag_t)CS8;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSAFLUSH, &raw) != 0) {
        vm_error(vm, "runtime", 0, 0, "cannot set terminal mode.");
        return NULL;
    }
    term_write("\x1b[?1049h\x1b[?7l\x1b[2J\x1b[H");
    g_term_active = 1;
    term_get_size(&g_term_rows, &g_term_cols);
    return make_number(vm, 0.0);
}

static Value *bi_term_leave(VM *vm, Value **args)
{
    double flag;

    if (!need_number(vm, args[0], "term_leave", &flag)) {
        return NULL;
    }
    if (flag != 0.0 && g_term_active) {
        (void)tcsetattr(0, TCSADRAIN, &g_term_old);
        g_term_active = 0;
        term_write("\x1b[0m\x1b[?7h\x1b[?25h\x1b[?1049l");
    }
    return make_number(vm, 0.0);
}

static Value *bi_term_size(VM *vm, Value **args)
{
    int rows;
    int cols;
    Value **items = arena_alloc(&vm->arena, 2 * sizeof(*items));

    (void)args;
    term_get_size(&rows, &cols);
    items[0] = make_number(vm, (double)rows);
    items[1] = make_number(vm, (double)cols);
    return make_list(vm, items, 2);
}

static const char *term_escape_name(const char *seq)
{
    if (str_eq(seq, "[A")) return "up";
    if (str_eq(seq, "[B")) return "down";
    if (str_eq(seq, "[C")) return "right";
    if (str_eq(seq, "[D")) return "left";
    if (str_eq(seq, "[H") || str_eq(seq, "OH") ||
        str_eq(seq, "[1~") || str_eq(seq, "[7~")) return "home";
    if (str_eq(seq, "[F") || str_eq(seq, "OF") ||
        str_eq(seq, "[4~") || str_eq(seq, "[8~")) return "end";
    if (str_eq(seq, "[3~")) return "delete";
    if (str_eq(seq, "[5~")) return "pageup";
    if (str_eq(seq, "[6~")) return "pagedown";
    return "escape";
}

static Value *bi_term_key(VM *vm, Value **args)
{
    double flag;
    unsigned char first;
    int got;

    if (!need_number(vm, args[0], "term_key", &flag)) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_string(vm, "", 0);
    }
    if (!g_term_active) {
        vm_error(vm, "runtime", 0, 0, "term_key needs term_enter first.");
        return NULL;
    }
    for (;;) {
        got = term_read_byte(200, &first);
        if (got == 1) {
            break;
        }
        if (got < 0) {
            vm_error(vm, "runtime", 0, 0, "terminal input closed.");
            return NULL;
        }
        {
            int rows;
            int cols;
            term_get_size(&rows, &cols);
            if (rows != g_term_rows || cols != g_term_cols) {
                g_term_rows = rows;
                g_term_cols = cols;
                return make_string(vm, "resize", 6);
            }
        }
    }
    term_get_size(&g_term_rows, &g_term_cols);
    if (first == 0x1B) {
        char seq[8];
        size_t slen = 0;
        while (slen < 4) {
            unsigned char nc;
            int r = term_read_byte(20, &nc);
            if (r <= 0) {
                break;
            }
            seq[slen++] = (char)nc;
            if (nc == '~') {
                break;
            }
            if (slen >= 2 && (seq[0] == '[' || seq[0] == 'O') &&
                isalpha(nc)) {
                break;
            }
        }
        seq[slen] = '\0';
        {
            const char *name = term_escape_name(seq);
            return make_string(vm, name, strlen(name));
        }
    }
    if (first == 13 || first == 10) {
        return make_string(vm, "enter", 5);
    }
    if (first == 127 || first == 8) {
        return make_string(vm, "backspace", 9);
    }
    if (first == 9) {
        return make_string(vm, "tab", 3);
    }
    if (first < 32) {
        if (first >= 1 && first <= 26) {
            char buf[8];
            buf[0] = 'c'; buf[1] = 't'; buf[2] = 'r'; buf[3] = 'l';
            buf[4] = '-';
            buf[5] = (char)(first + 96);
            return make_string(vm, buf, 6);
        }
        return make_string(vm, "unknown", 7);
    }
    if (first >= 0xC0) {
        char buf[8];
        size_t want = first < 0xE0 ? 2 : first < 0xF0 ? 3 : 4;
        size_t have = 1;
        buf[0] = (char)first;
        while (have < want) {
            unsigned char nc;
            int r = term_read_byte(50, &nc);
            if (r != 1) {
                break;
            }
            buf[have++] = (char)nc;
        }
        return make_string(vm, buf, have);
    }
    {
        char one = (char)first;
        return make_string(vm, &one, 1);
    }
}

static Value *bi_event_loop(VM *vm, Value **args)
{
    Value *current = args[1];

    if (!need_func(vm, args[0], "event_loop")) {
        return NULL;
    }
    for (;;) {
        Value *result = apply_value(vm, args[0], current);
        Value *done;
        size_t done_at;
        size_t state_at;
        double flag;

        if (vm->failed) {
            return NULL;
        }
        result = need_record(vm, result, "event_loop step");
        if (result == NULL) {
            return NULL;
        }
        done_at = record_find(result, "done");
        state_at = record_find(result, "state");
        if (done_at == NO_INDEX || state_at == NO_INDEX) {
            vm_error(vm, "runtime", 0, 0,
                     "event_loop step must return a record with fields done and state.");
            return NULL;
        }
        done = result->as.record.fields[done_at].value;
        if (!need_number(vm, done, "event_loop done field", &flag)) {
            return NULL;
        }
        if (flag != 0.0) {
            return result->as.record.fields[state_at].value;
        }
        current = result->as.record.fields[state_at].value;
    }
}

static Value *bi_io_set_exit(VM *vm, Value **args)
{
    long long code = 0;

    if (!need_int(vm, args[0], "io_set_exit", &code)) {
        return NULL;
    }
    vm->exit_code = (int)code;
    vm->suppress_final = 1;
    return make_number(vm, 0.0);
}

static int need_gov_amount(VM *vm, const Value *v, const char *who,
                           double *out)
{
    double d;
    if (!need_number(vm, v, who, &d)) {
        return 0;
    }
    if (!isfinite(d) || d < 0.0 || d > 9.0e15 ||
        d != (double)(long long)d) {
        vm_error(vm, "runtime", 0, 0,
                 "%s needs a non-negative integer.", who);
        return 0;
    }
    *out = d;
    return 1;
}

static Value *bi_gov_malloc(VM *vm, Value **args)
{
    double amount;
    if (!need_gov_amount(vm, args[0], "gov_malloc", &amount)) {
        return NULL;
    }
    if (amount == 0.0) {
        amount = 1.0;
    }
    if (vm->gov_malloc_limit > 0.0 &&
        (vm->gov_malloc_used >= vm->gov_malloc_limit ||
         amount > vm->gov_malloc_limit - vm->gov_malloc_used)) {
        return make_number(vm, 0.0);
    }
    vm->gov_malloc_used += amount;
    return make_number(vm, 1.0);
}

static Value *bi_gov_free(VM *vm, Value **args)
{
    double amount;
    if (!need_gov_amount(vm, args[0], "gov_free", &amount)) {
        return NULL;
    }
    if (amount >= vm->gov_malloc_used) {
        vm->gov_malloc_used = 0.0;
    } else {
        vm->gov_malloc_used -= amount;
    }
    return make_number(vm, 1.0);
}

static Value *bi_gov_thread_enter(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_thread_enter", &ignored)) {
        return NULL;
    }
    if (vm->gov_thread_limit > 0.0 &&
        vm->gov_thread_active >= vm->gov_thread_limit) {
        return make_number(vm, 0.0);
    }
    vm->gov_thread_active += 1.0;
    return make_number(vm, 1.0);
}

static Value *bi_gov_thread_leave(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_thread_leave", &ignored)) {
        return NULL;
    }
    if (vm->gov_thread_active > 0.0) {
        vm->gov_thread_active -= 1.0;
    }
    return make_number(vm, 1.0);
}

static Value *bi_gov_malloc_limit(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_malloc_limit", &ignored)) {
        return NULL;
    }
    return make_number(vm, vm->gov_malloc_limit);
}

static Value *bi_gov_malloc_used(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_malloc_used", &ignored)) {
        return NULL;
    }
    return make_number(vm, vm->gov_malloc_used);
}

static Value *bi_gov_thread_limit(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_thread_limit", &ignored)) {
        return NULL;
    }
    return make_number(vm, vm->gov_thread_limit);
}

static Value *bi_gov_thread_active(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_thread_active", &ignored)) {
        return NULL;
    }
    return make_number(vm, vm->gov_thread_active);
}

static Value *bi_gov_hardened(VM *vm, Value **args)
{
    double ignored;
    if (!need_gov_amount(vm, args[0], "gov_hardened", &ignored)) {
        return NULL;
    }
    return make_number(vm, vm->gov_hardened);
}

#ifndef RILL_NATIVE_RUNTIME
static void print_usage(FILE *out)
{
    fputs("usage: ballc [-I DIR | --include-path DIR]... [--governor FILE]... FILE.rill [ARGS...]\n"
          "       ballc [-I DIR | --include-path DIR]... [--governor FILE]... -e 'EXPRESSION' [ARGS...]\n",
          out);
}
#endif

static void print_vm_error(VM *vm)
{
    char posbuf[64];
    int n;

    fputs("ballc: ", stderr);
    fputs(vm->phase, stderr);
    fputs(" error", stderr);
    if (vm->line > 0) {
        n = snprintf(posbuf, sizeof(posbuf), " at line %d, column %d",
                     vm->line, vm->col);
        if (n > 0) {
            fputs(posbuf, stderr);
        }
    }
    fputs(": ", stderr);
    fputs(vm->msg, stderr);
    fputc('\n', stderr);
}

/* -------------------------------------------------------------------------
 * Direct x86-64 native code backend
 *
 * The backend compiles the full parsed BALL program to x86-64 machine code.
 * The generated code calls a small exported helper API in this runtime for
 * values and builtins.  It writes a new ELF load segment after the runtime
 * code, patches main to jump to the generated entry, and embeds the clean
 * runtime core so a self-hosted compiler produces an identical fixed point.
 * ---------------------------------------------------------------------- */

#define RILL_NATIVE_EMBED_MARKER "\nRILL_NATIVE_EMBED_V1\n"
#define RILL_NATIVE_EMBED_MARKER_LEN (sizeof(RILL_NATIVE_EMBED_MARKER) - 1)

static unsigned int rd_u16(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8);
}

static unsigned int rd_u32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned long long rd_u64(const unsigned char *p)
{
    unsigned long long v = 0;
    int i;
    for (i = 7; i >= 0; i--) {
        v = (v << 8) | (unsigned long long)p[i];
    }
    return v;
}

static void wr_u16(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v & 255u);
    p[1] = (unsigned char)((v >> 8) & 255u);
}

static void wr_u32(unsigned char *p, unsigned int v)
{
    p[0] = (unsigned char)(v & 255u);
    p[1] = (unsigned char)((v >> 8) & 255u);
    p[2] = (unsigned char)((v >> 16) & 255u);
    p[3] = (unsigned char)((v >> 24) & 255u);
}

static void wr_u64(unsigned char *p, unsigned long long v)
{
    int i;
    for (i = 0; i < 8; i++) {
        p[i] = (unsigned char)((v >> (8 * i)) & 255u);
    }
}

static size_t align_up(size_t x, size_t a)
{
    return (x + a - 1u) & ~(a - 1u);
}

static size_t find_marker_bytes(const unsigned char *data, size_t len,
                                const char *marker, size_t mlen)
{
    size_t i;
    size_t j;
    if (len < mlen) {
        return NO_INDEX;
    }
    for (i = 0; i + mlen <= len; i++) {
        for (j = 0; j < mlen; j++) {
            if (data[i + j] != (unsigned char)marker[j]) {
                break;
            }
        }
        if (j == mlen) {
            return i;
        }
    }
    return NO_INDEX;
}

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
} CodeBuf;

typedef struct {
    size_t at;
    int kind; /* 0 = data offset, 1 = function id */
    size_t target;
} CGReloc;

typedef struct {
    const char **params;
    size_t nparams;
    Node *body;
    size_t fn_id;
} CGFnJob;

enum {
    API_INIT,
    API_GLOBALS,
    API_FINISH,
    API_ENV_BIND,
    API_ENV_GET,
    API_NUM,
    API_STR,
    API_LIST_NEW,
    API_LIST_SET,
    API_RECORD_NEW,
    API_RECORD_SET,
    API_CLOSURE_NEW,
    API_FIELD,
    API_NEG,
    API_BINARY,
    API_CALL1,
    API_SET_GOV,
    API_COUNT
};

static const char *const API_NAMES[API_COUNT] = {
    "rill_api_init", "rill_api_globals", "rill_api_finish",
    "rill_api_env_bind", "rill_api_env_get", "rill_api_num",
    "rill_api_str", "rill_api_list_new", "rill_api_list_set",
    "rill_api_record_new", "rill_api_record_set", "rill_api_closure_new",
    "rill_api_field", "rill_api_neg", "rill_api_binary", "rill_api_call1",
    "rill_api_set_gov"
};

typedef struct {
    CodeBuf code;
    CodeBuf data;
    CGReloc *relocs;
    size_t nrelocs;
    size_t caprel;
    CGFnJob *jobs;
    size_t njobs;
    size_t capjobs;
    size_t next_fn_id;
    size_t *fn_offsets;
    size_t fn_cap;
    unsigned long long api[API_COUNT];
    unsigned long long new_vaddr;
} CodeGen;

typedef struct {
    CodeGen *cg;
    size_t *err_jumps;
    size_t nerr;
    size_t caperr;
    size_t pro_imm_pos;
    int next_slot;
    int max_slot;
} FnEmit;

static void cb_reserve(CodeBuf *b, size_t extra)
{
    size_t need = b->len + extra;
    size_t cap;
    if (need <= b->cap) {
        return;
    }
    cap = b->cap ? b->cap : 256;
    while (cap < need) {
        cap *= 2;
    }
    b->data = xrealloc(b->data, cap);
    b->cap = cap;
}

static void cb_u8(CodeBuf *b, unsigned int v)
{
    cb_reserve(b, 1);
    b->data[b->len++] = (unsigned char)(v & 255u);
}

static void cb_u32(CodeBuf *b, unsigned long long v)
{
    size_t i;
    cb_reserve(b, 4);
    for (i = 0; i < 4; i++) {
        b->data[b->len++] = (unsigned char)((v >> (8 * i)) & 255u);
    }
}

static void cb_u64(CodeBuf *b, unsigned long long v)
{
    size_t i;
    cb_reserve(b, 8);
    for (i = 0; i < 8; i++) {
        b->data[b->len++] = (unsigned char)((v >> (8 * i)) & 255u);
    }
}

static void cb_put(CodeBuf *b, const unsigned char *p, size_t n)
{
    size_t i;
    cb_reserve(b, n);
    for (i = 0; i < n; i++) {
        b->data[b->len++] = p[i];
    }
}

static void cg_add_reloc(CodeGen *cg, size_t at, int kind, size_t target)
{
    if (cg->nrelocs == cg->caprel) {
        cg->caprel = cg->caprel ? cg->caprel * 2 : 64;
        cg->relocs = xrealloc(cg->relocs,
                              cg->caprel * sizeof(*cg->relocs));
    }
    cg->relocs[cg->nrelocs].at = at;
    cg->relocs[cg->nrelocs].kind = kind;
    cg->relocs[cg->nrelocs].target = target;
    cg->nrelocs++;
}

static size_t cg_add_string(CodeGen *cg, const char *s, size_t len)
{
    size_t off = cg->data.len;
    size_t i;
    for (i = 0; i < len; i++) {
        cb_u8(&cg->data, (unsigned char)s[i]);
    }
    cb_u8(&cg->data, 0);
    return off;
}

static void cg_add_job(CodeGen *cg, const char **params, size_t nparams,
                       Node *body)
{
    CGFnJob *job;
    if (cg->njobs == cg->capjobs) {
        cg->capjobs = cg->capjobs ? cg->capjobs * 2 : 16;
        cg->jobs = xrealloc(cg->jobs, cg->capjobs * sizeof(*cg->jobs));
    }
    if (cg->next_fn_id >= cg->fn_cap) {
        size_t old = cg->fn_cap;
        size_t cap = old ? old * 2 : 16;
        size_t k;
        cg->fn_offsets = xrealloc(cg->fn_offsets,
                                  cap * sizeof(*cg->fn_offsets));
        for (k = old; k < cap; k++) {
            cg->fn_offsets[k] = 0;
        }
        cg->fn_cap = cap;
    }
    job = &cg->jobs[cg->njobs++];
    job->params = params;
    job->nparams = nparams;
    job->body = body;
    job->fn_id = cg->next_fn_id++;
}

static void emit_mov_imm64(CodeBuf *b, int reg, unsigned long long imm)
{
    unsigned char rex = (unsigned char)(0x48 | ((reg >> 3) & 1));
    cb_u8(b, rex);
    cb_u8(b, 0xB8 + (reg & 7));
    cb_u64(b, imm);
}

static void emit_mov_u32(CodeBuf *b, int reg, unsigned int imm)
{
    if (reg >= 8) {
        cb_u8(b, 0x41);
    }
    cb_u8(b, 0xB8 + (reg & 7));
    cb_u32(b, imm);
}

static void emit_load_slot(CodeBuf *b, int reg, int slot)
{
    int disp = -8 * (slot + 1);
    unsigned char rex = (unsigned char)(0x48 | (((reg >> 3) & 1) << 2));
    cb_u8(b, rex);
    cb_u8(b, 0x8B);
    cb_u8(b, (unsigned char)(0x80 | ((reg & 7) << 3) | 5));
    cb_u32(b, (unsigned int)disp);
}

static void emit_store_slot(CodeBuf *b, int slot, int reg)
{
    int disp = -8 * (slot + 1);
    unsigned char rex = (unsigned char)(0x48 | (((reg >> 3) & 1) << 2));
    cb_u8(b, rex);
    cb_u8(b, 0x89);
    cb_u8(b, (unsigned char)(0x80 | ((reg & 7) << 3) | 5));
    cb_u32(b, (unsigned int)disp);
}

static void emit_mov_reg(CodeBuf *b, int dst, int src)
{
    unsigned char rex = (unsigned char)(0x48 | (((src >> 3) & 1) << 2) |
                                       ((dst >> 3) & 1));
    cb_u8(b, rex);
    cb_u8(b, 0x89);
    cb_u8(b, (unsigned char)(0xC0 | ((src & 7) << 3) | (dst & 7)));
}

static void emit_check(FnEmit *e)
{
    CodeBuf *b = &e->cg->code;
    cb_u8(b, 0x48);
    cb_u8(b, 0x85);
    cb_u8(b, 0xC0);
    cb_u8(b, 0x0F);
    cb_u8(b, 0x84);
    if (e->nerr == e->caperr) {
        e->caperr = e->caperr ? e->caperr * 2 : 16;
        e->err_jumps = xrealloc(e->err_jumps,
                                e->caperr * sizeof(*e->err_jumps));
    }
    e->err_jumps[e->nerr++] = b->len;
    cb_u32(b, 0);
}

static void emit_api_call(FnEmit *e, int api, int check)
{
    CodeBuf *b = &e->cg->code;
    emit_mov_imm64(b, 0, e->cg->api[api]);
    cb_u8(b, 0xFF);
    cb_u8(b, 0xD0);
    if (check) {
        emit_check(e);
    }
}

static void emit_imm_placeholder(FnEmit *e, int reg, int kind, size_t target)
{
    CodeBuf *b = &e->cg->code;
    unsigned char rex = (unsigned char)(0x48 | ((reg >> 3) & 1));
    cb_u8(b, rex);
    cb_u8(b, 0xB8 + (reg & 7));
    cg_add_reloc(e->cg, b->len, kind, target);
    cb_u64(b, 0);
}

static void emit_name(FnEmit *e, int reg, const char *name)
{
    size_t off = cg_add_string(e->cg, name, strlen(name));
    emit_imm_placeholder(e, reg, 0, off);
}

static void emit_prologue(FnEmit *e)
{
    CodeBuf *b = &e->cg->code;
    cb_u8(b, 0x55);
    cb_u8(b, 0x48);
    cb_u8(b, 0x89);
    cb_u8(b, 0xE5);
    cb_u8(b, 0x48);
    cb_u8(b, 0x81);
    cb_u8(b, 0xEC);
    e->pro_imm_pos = b->len;
    cb_u32(b, 0);
}

static int alloc_slot(FnEmit *e)
{
    int s = e->next_slot++;
    if (e->next_slot > e->max_slot) {
        e->max_slot = e->next_slot;
    }
    return s;
}

static void gen_expr(FnEmit *e, Node *node, int env_slot);

static void emit_closure(FnEmit *e, const char **params, size_t nparams,
                         Node *body, int env_slot)
{
    CodeGen *cg = e->cg;
    size_t id;
    cg_add_job(cg, params, nparams, body);
    id = cg->jobs[cg->njobs - 1].fn_id;
    emit_load_slot(&cg->code, 7, 0);
    emit_load_slot(&cg->code, 6, env_slot);
    emit_imm_placeholder(e, 2, 1, id);
    emit_api_call(e, API_CLOSURE_NEW, 1);
}

static void gen_expr(FnEmit *e, Node *node, int env_slot)
{
    CodeBuf *b = &e->cg->code;
    int saved = e->next_slot;
    int slot;
    int before;
    size_t i;
    unsigned long long bits;

    switch (node->kind) {
    case N_NUMBER:
        emit_load_slot(b, 7, 0);
        bits = 0;
        {
            double d = node->as.number;
            const unsigned char *p = (const unsigned char *)&d;
            for (i = 0; i < 8; i++) {
                bits |= ((unsigned long long)p[i]) << (8 * i);
            }
        }
        emit_mov_imm64(b, 0, bits);
        cb_u8(b, 0x66);
        cb_u8(b, 0x48);
        cb_u8(b, 0x0F);
        cb_u8(b, 0x6E);
        cb_u8(b, 0xC0);
        emit_api_call(e, API_NUM, 1);
        break;

    case N_STRING: {
        size_t off = cg_add_string(e->cg, node->as.string.data,
                                   node->as.string.len);
        emit_load_slot(b, 7, 0);
        emit_imm_placeholder(e, 6, 0, off);
        emit_mov_imm64(b, 2, node->as.string.len);
        emit_api_call(e, API_STR, 1);
        break;
    }

    case N_VAR:
        emit_load_slot(b, 7, 0);
        emit_load_slot(b, 6, env_slot);
        emit_name(e, 2, node->as.name);
        emit_api_call(e, API_ENV_GET, 1);
        break;

    case N_LIST: {
        emit_load_slot(b, 7, 0);
        emit_mov_imm64(b, 6, node->as.list.len);
        emit_api_call(e, API_LIST_NEW, 1);
        slot = alloc_slot(e);
        emit_store_slot(b, slot, 0);
        for (i = 0; i < node->as.list.len; i++) {
            before = e->next_slot;
            gen_expr(e, node->as.list.items[i], env_slot);
            e->next_slot = before;
            emit_mov_reg(b, 1, 0);
            emit_load_slot(b, 7, 0);
            emit_load_slot(b, 6, slot);
            emit_mov_imm64(b, 2, i);
            emit_api_call(e, API_LIST_SET, 1);
        }
        emit_load_slot(b, 0, slot);
        break;
    }

    case N_RECORD: {
        emit_load_slot(b, 7, 0);
        emit_mov_imm64(b, 6, node->as.record.len);
        emit_api_call(e, API_RECORD_NEW, 1);
        slot = alloc_slot(e);
        emit_store_slot(b, slot, 0);
        for (i = 0; i < node->as.record.len; i++) {
            before = e->next_slot;
            gen_expr(e, node->as.record.values[i], env_slot);
            e->next_slot = before;
            emit_mov_reg(b, 8, 0);
            emit_load_slot(b, 7, 0);
            emit_load_slot(b, 6, slot);
            emit_mov_imm64(b, 2, i);
            emit_name(e, 1, node->as.record.names[i]);
            emit_api_call(e, API_RECORD_SET, 1);
        }
        emit_load_slot(b, 0, slot);
        break;
    }

    case N_FN:
        emit_closure(e, node->as.fn.params, node->as.fn.nparams,
                     node->as.fn.body, env_slot);
        break;

    case N_LET: {
        int new_env;
        gen_expr(e, node->as.let.value, env_slot);
        emit_mov_reg(b, 1, 0);
        emit_load_slot(b, 7, 0);
        emit_load_slot(b, 6, env_slot);
        emit_name(e, 2, node->as.let.name);
        emit_api_call(e, API_ENV_BIND, 1);
        new_env = alloc_slot(e);
        emit_store_slot(b, new_env, 0);
        gen_expr(e, node->as.let.body, new_env);
        break;
    }

    case N_FIELD:
        gen_expr(e, node->as.field.obj, env_slot);
        emit_mov_reg(b, 6, 0);
        emit_load_slot(b, 7, 0);
        emit_name(e, 2, node->as.field.name);
        emit_api_call(e, API_FIELD, 1);
        break;

    case N_UNARY:
        gen_expr(e, node->as.unary.operand, env_slot);
        emit_mov_reg(b, 6, 0);
        emit_load_slot(b, 7, 0);
        emit_api_call(e, API_NEG, 1);
        break;

    case N_BINARY:
        gen_expr(e, node->as.binary.left, env_slot);
        slot = alloc_slot(e);
        emit_store_slot(b, slot, 0);
        gen_expr(e, node->as.binary.right, env_slot);
        emit_mov_reg(b, 1, 0);
        emit_load_slot(b, 2, slot);
        emit_load_slot(b, 7, 0);
        emit_mov_u32(b, 6, (unsigned int)node->as.binary.op);
        emit_api_call(e, API_BINARY, 1);
        break;

    case N_CALL: {
        int fn_slot;
        gen_expr(e, node->as.call.func, env_slot);
        fn_slot = alloc_slot(e);
        emit_store_slot(b, fn_slot, 0);
        for (i = 0; i < node->as.call.nargs; i++) {
            before = e->next_slot;
            gen_expr(e, node->as.call.args[i], env_slot);
            e->next_slot = before;
            emit_mov_reg(b, 2, 0);
            emit_load_slot(b, 7, 0);
            emit_load_slot(b, 6, fn_slot);
            emit_api_call(e, API_CALL1, 1);
            emit_store_slot(b, fn_slot, 0);
        }
        emit_load_slot(b, 0, fn_slot);
        break;
    }
    }
    e->next_slot = saved;
}

static void emit_job(CodeGen *cg, CGFnJob *job)
{
    FnEmit e;
    CodeBuf *b = &cg->code;
    size_t err_target;
    size_t i;
    int frame;

    e.cg = cg;
    e.err_jumps = NULL;
    e.nerr = 0;
    e.caperr = 0;
    e.next_slot = 3;
    e.max_slot = 3;
    cg->fn_offsets[job->fn_id] = b->len;
    emit_prologue(&e);
    emit_store_slot(b, 0, 7);
    emit_store_slot(b, 1, 6);
    emit_store_slot(b, 2, 2);
    emit_load_slot(b, 7, 0);
    emit_load_slot(b, 6, 1);
    emit_name(&e, 2, job->params[0]);
    emit_load_slot(b, 1, 2);
    emit_api_call(&e, API_ENV_BIND, 1);
    emit_store_slot(b, 1, 0);
    if (job->nparams == 1) {
        gen_expr(&e, job->body, 1);
    } else {
        emit_closure(&e, job->params + 1, job->nparams - 1, job->body, 1);
    }
    cb_u8(b, 0xC9);
    cb_u8(b, 0xC3);
    err_target = b->len;
    cb_u8(b, 0x31);
    cb_u8(b, 0xC0);
    cb_u8(b, 0xC9);
    cb_u8(b, 0xC3);
    for (i = 0; i < e.nerr; i++) {
        size_t pos = e.err_jumps[i];
        long rel = (long)err_target - (long)(pos + 4);
        wr_u32(b->data + pos, (unsigned int)rel);
    }
    frame = (int)align_up((size_t)e.max_slot * 8u, 16u);
    wr_u32(b->data + e.pro_imm_pos, (unsigned int)frame);
    free(e.err_jumps);
}

static void emit_set_gov(FnEmit *e, int which, double value)
{
    CodeBuf *b = &e->cg->code;
    unsigned long long bits = 0;
    const unsigned char *p = (const unsigned char *)&value;
    int i;
    for (i = 0; i < 8; i++) {
        bits |= ((unsigned long long)p[i]) << (8 * i);
    }
    emit_load_slot(b, 7, 0);
    emit_mov_u32(b, 6, (unsigned int)which);
    emit_mov_imm64(b, 0, bits);
    cb_u8(b, 0x66);
    cb_u8(b, 0x48);
    cb_u8(b, 0x0F);
    cb_u8(b, 0x6E);
    cb_u8(b, 0xC0);
    emit_mov_imm64(b, 0, e->cg->api[API_SET_GOV]);
    cb_u8(b, 0xFF);
    cb_u8(b, 0xD0);
}

static void emit_entry(CodeGen *cg, Program *prog, VM *govvm)
{
    FnEmit e;
    CodeBuf *b = &cg->code;
    size_t err_target;
    size_t i;
    int saved;
    int frame;

    e.cg = cg;
    e.err_jumps = NULL;
    e.nerr = 0;
    e.caperr = 0;
    e.next_slot = 2;
    e.max_slot = 2;
    emit_prologue(&e);
    emit_mov_imm64(b, 0, cg->api[API_INIT]);
    cb_u8(b, 0xFF);
    cb_u8(b, 0xD0);
    emit_store_slot(b, 0, 0);
    emit_load_slot(b, 7, 0);
    emit_api_call(&e, API_GLOBALS, 1);
    emit_store_slot(b, 1, 0);
    emit_set_gov(&e, 0, govvm->gov_malloc_limit);
    emit_set_gov(&e, 1, govvm->gov_thread_limit);
    emit_set_gov(&e, 2, govvm->gov_hardened);
    for (i = 0; i < prog->ndefs; i++) {
        saved = e.next_slot;
        gen_expr(&e, prog->defs[i].expr, 1);
        e.next_slot = saved;
        emit_mov_reg(b, 1, 0);
        emit_load_slot(b, 7, 0);
        emit_load_slot(b, 6, 1);
        emit_name(&e, 2, prog->defs[i].name);
        emit_api_call(&e, API_ENV_BIND, 1);
        emit_store_slot(b, 1, 0);
    }
    saved = e.next_slot;
    gen_expr(&e, prog->result, 1);
    e.next_slot = saved;
    emit_mov_reg(b, 6, 0);
    emit_load_slot(b, 7, 0);
    emit_api_call(&e, API_FINISH, 0);
    cb_u8(b, 0xC9);
    cb_u8(b, 0xC3);
    err_target = b->len;
    emit_load_slot(b, 7, 0);
    emit_mov_u32(b, 6, 0);
    emit_api_call(&e, API_FINISH, 0);
    cb_u8(b, 0xC9);
    cb_u8(b, 0xC3);
    for (i = 0; i < e.nerr; i++) {
        size_t pos = e.err_jumps[i];
        long rel = (long)err_target - (long)(pos + 4);
        wr_u32(b->data + pos, (unsigned int)rel);
    }
    frame = (int)align_up((size_t)e.max_slot * 8u, 16u);
    wr_u32(b->data + e.pro_imm_pos, (unsigned int)frame);
    free(e.err_jumps);
}

static int elf_find_symbol(const unsigned char *elf, size_t len,
                           const char *name, unsigned long long *out)
{
    unsigned long long shoff;
    unsigned int shentsize;
    unsigned int shnum;
    unsigned int i;
    if (len < 64 || elf[0] != 127 || elf[1] != 'E' || elf[2] != 'L' ||
        elf[3] != 'F') {
        return 0;
    }
    shoff = rd_u64(elf + 40);
    shentsize = rd_u16(elf + 58);
    shnum = rd_u16(elf + 60);
    if (shentsize < 64 || shoff + (unsigned long long)shentsize * shnum > len) {
        return 0;
    }
    for (i = 0; i < shnum; i++) {
        const unsigned char *sh = elf + shoff + (size_t)i * shentsize;
        unsigned int type = rd_u32(sh + 4);
        if (type == 2) { /* SHT_SYMTAB */
            unsigned long long off = rd_u64(sh + 24);
            unsigned long long size = rd_u64(sh + 32);
            unsigned int link = rd_u32(sh + 40);
            const unsigned char *strsh;
            unsigned long long stroff;
            unsigned long long j;
            if (link >= shnum) {
                return 0;
            }
            strsh = elf + shoff + (size_t)link * shentsize;
            stroff = rd_u64(strsh + 24);
            for (j = 0; j + 24 <= size; j += 24) {
                const unsigned char *sym = elf + off + j;
                unsigned int nm = rd_u32(sym);
                const char *s;
                if (stroff + nm >= len) {
                    continue;
                }
                s = (const char *)(elf + stroff + nm);
                if (str_eq(s, name)) {
                    *out = rd_u64(sym + 8);
                    return 1;
                }
            }
        }
    }
    return 0;
}

static int elf_vaddr_to_offset(const unsigned char *elf, size_t len,
                               unsigned long long addr,
                               unsigned long long *out)
{
    unsigned long long phoff;
    unsigned int phentsize;
    unsigned int phnum;
    unsigned int i;
    phoff = rd_u64(elf + 32);
    phentsize = rd_u16(elf + 54);
    phnum = rd_u16(elf + 56);
    if (phentsize < 56 || phoff + (unsigned long long)phentsize * phnum > len) {
        return 0;
    }
    for (i = 0; i < phnum; i++) {
        const unsigned char *ph = elf + phoff + (size_t)i * phentsize;
        if (rd_u32(ph) == 1) {
            unsigned long long off = rd_u64(ph + 8);
            unsigned long long va = rd_u64(ph + 16);
            unsigned long long fsz = rd_u64(ph + 32);
            if (addr >= va && addr < va + fsz) {
                *out = off + (addr - va);
                return 1;
            }
        }
    }
    return 0;
}

static size_t elf_file_span(const unsigned char *elf, size_t len)
{
    unsigned long long shoff;
    unsigned int shentsize;
    unsigned int shnum;
    unsigned long long phoff;
    unsigned int phentsize;
    unsigned int phnum;
    size_t end = 0;
    unsigned int i;
    if (len < 64 || elf[0] != 127 || elf[1] != 'E' || elf[2] != 'L' ||
        elf[3] != 'F') {
        return 0;
    }
    shoff = rd_u64(elf + 40);
    shentsize = rd_u16(elf + 58);
    shnum = rd_u16(elf + 60);
    phoff = rd_u64(elf + 32);
    phentsize = rd_u16(elf + 54);
    phnum = rd_u16(elf + 56);
    if (shoff + (unsigned long long)shentsize * shnum > len ||
        phoff + (unsigned long long)phentsize * phnum > len) {
        return 0;
    }
    end = (size_t)(shoff + (unsigned long long)shentsize * shnum);
    if ((size_t)(phoff + (unsigned long long)phentsize * phnum) > end) {
        end = (size_t)(phoff + (unsigned long long)phentsize * phnum);
    }
    for (i = 0; i < phnum; i++) {
        const unsigned char *ph = elf + phoff + (size_t)i * phentsize;
        if (phentsize >= 56 && rd_u32(ph) == 1) {
            size_t e = (size_t)(rd_u64(ph + 8) + rd_u64(ph + 32));
            if (e > end) {
                end = e;
            }
        }
    }
    return end;
}

static unsigned long long elf_max_vaddr(const unsigned char *elf, size_t len)
{
    unsigned long long phoff = rd_u64(elf + 32);
    unsigned int phentsize = rd_u16(elf + 54);
    unsigned int phnum = rd_u16(elf + 56);
    unsigned long long max = 0;
    unsigned int i;
    if (phentsize < 56 || phoff + (unsigned long long)phentsize * phnum > len) {
        return 0;
    }
    for (i = 0; i < phnum; i++) {
        const unsigned char *ph = elf + phoff + (size_t)i * phentsize;
        if (rd_u32(ph) == 1) {
            unsigned long long end = rd_u64(ph + 16) + rd_u64(ph + 40);
            if (end > max) {
                max = end;
            }
        }
    }
    return max;
}

static unsigned char *native_compile_program(VM *vm, const char *source,
                                             const unsigned char *tmpl,
                                             size_t tmpl_len,
                                             size_t *out_len)
{
    VM cvm;
    TokenVec tv;
    Parser parser;
    Program *prog;
    CodeGen cg;
    size_t csrc_pos;
    const unsigned char *core;
    size_t core_len;
    size_t tail_len;
    unsigned long long main_addr;
    unsigned long long main_off;
    unsigned long long max_vaddr;
    size_t seg_off;
    size_t seg_len;
    size_t table_len;
    size_t ph_off;
    unsigned int phnum0;
    unsigned int phentsize0;
    size_t i;
    CodeBuf out;
    unsigned char *result;
    int ok = 1;

    core = tmpl;
    core_len = elf_file_span(tmpl, tmpl_len);
    if (core_len == 0 || core_len > tmpl_len) {
        core_len = tmpl_len;
    }
    csrc_pos = find_marker_bytes(tmpl + core_len, tmpl_len - core_len,
                                 RILL_NATIVE_CSRC_MARKER,
                                 RILL_NATIVE_CSRC_MARKER_LEN);
    if (csrc_pos == NO_INDEX) {
        tail_len = 0;
    } else {
        csrc_pos += core_len;
        core_len = csrc_pos;
        tail_len = tmpl_len - csrc_pos;
    }
    if (core_len < 64 || core[0] != 127 || core[1] != 'E' ||
        core[2] != 'L' || core[3] != 'F' || rd_u16(core + 18) != 62 ||
        rd_u16(core + 16) != 2) {
        vm_error(vm, "native", 0, 0,
                 "native runtime is not an x86-64 executable ELF.");
        return NULL;
    }
    {
        int a;
        for (a = 0; a < API_COUNT; a++) {
            if (!elf_find_symbol(core, core_len, API_NAMES[a], &cg.api[a])) {
                vm_error(vm, "native", 0, 0,
                         "native runtime has no %s helper.", API_NAMES[a]);
                return NULL;
            }
        }
    }
    if (!elf_find_symbol(core, core_len, "main", &main_addr) ||
        !elf_vaddr_to_offset(core, core_len, main_addr, &main_off)) {
        vm_error(vm, "native", 0, 0, "native runtime has no main symbol.");
        return NULL;
    }

    vm_init(&cvm, 0, NULL);
    c_scan_governor(&cvm, source);
    if (cvm.failed) {
        vm_error(vm, cvm.phase, cvm.line, cvm.col, "%s", cvm.msg);
        arena_free(&cvm.arena);
        return NULL;
    }
    tv = lex(&cvm, source);
    if (cvm.failed) {
        vm_error(vm, cvm.phase, cvm.line, cvm.col, "%s", cvm.msg);
        free(tv.items);
        arena_free(&cvm.arena);
        return NULL;
    }
    parser.vm = &cvm;
    parser.tokens = tv.items;
    parser.len = tv.len;
    parser.pos = 0;
    prog = parse_program(&parser);
    free(tv.items);
    if (prog == NULL || cvm.failed) {
        vm_error(vm, cvm.phase, cvm.line, cvm.col, "%s",
                 cvm.msg[0] ? cvm.msg : "invalid program");
        arena_free(&cvm.arena);
        return NULL;
    }

    seg_off = align_up(core_len, 4096u);
    max_vaddr = elf_max_vaddr(core, core_len);
    if (max_vaddr > 0x400000ULL + (unsigned long long)seg_off) {
        vm_error(vm, "native", 0, 0,
                 "native runtime load layout is not supported.");
        arena_free(&cvm.arena);
        return NULL;
    }
    cg.new_vaddr = 0x400000ULL + (unsigned long long)seg_off;
    cg.code.data = NULL;
    cg.code.len = 0;
    cg.code.cap = 0;
    cg.data.data = NULL;
    cg.data.len = 0;
    cg.data.cap = 0;
    cg.relocs = NULL;
    cg.nrelocs = 0;
    cg.caprel = 0;
    cg.jobs = NULL;
    cg.njobs = 0;
    cg.capjobs = 0;
    cg.next_fn_id = 0;
    cg.fn_offsets = NULL;
    cg.fn_cap = 0;

    emit_entry(&cg, prog, &cvm);
    for (i = 0; i < cg.njobs; i++) {
        emit_job(&cg, &cg.jobs[i]);
    }
    phnum0 = rd_u16(core + 56);
    phentsize0 = rd_u16(core + 54);
    table_len = (size_t)(phnum0 + 1) * phentsize0;
    seg_len = cg.code.len + cg.data.len + table_len;
    {
        unsigned long long data_vaddr = cg.new_vaddr + cg.code.len;
        for (i = 0; i < cg.nrelocs; i++) {
            unsigned long long target;
            if (cg.relocs[i].kind == 0) {
                target = data_vaddr + cg.relocs[i].target;
            } else {
                target = cg.new_vaddr + cg.fn_offsets[cg.relocs[i].target];
            }
            wr_u64(cg.code.data + cg.relocs[i].at, target);
        }
    }

    out.data = NULL;
    out.len = 0;
    out.cap = 0;
    cb_put(&out, core, core_len);
    while (out.len < seg_off) {
        cb_u8(&out, 0);
    }
    cb_put(&out, cg.code.data, cg.code.len);
    cb_put(&out, cg.data.data, cg.data.len);
    ph_off = out.len;
    {
        unsigned long long phoff = rd_u64(core + 32);
        unsigned int phentsize = rd_u16(core + 54);
        unsigned int phnum = rd_u16(core + 56);
        for (i = 0; i < (size_t)phnum * phentsize; i++) {
            cb_u8(&out, core[phoff + i]);
        }
        for (i = 0; i < phentsize; i++) {
            cb_u8(&out, 0);
        }
        for (i = 0; i < phnum; i++) {
            unsigned char *entry = out.data + ph_off + i * phentsize;
            if (rd_u32(entry) == 6) { /* PT_PHDR */
                wr_u64(entry + 8, ph_off);
                wr_u64(entry + 16, 0x400000ULL + ph_off);
                wr_u64(entry + 24, 0x400000ULL + ph_off);
                wr_u64(entry + 32, table_len);
                wr_u64(entry + 40, table_len);
            }
        }
        wr_u32(out.data + ph_off + (size_t)phnum * phentsize + 0, 1);
        wr_u32(out.data + ph_off + (size_t)phnum * phentsize + 4, 5);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 8, seg_off);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 16,
               cg.new_vaddr);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 24,
               cg.new_vaddr);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 32, seg_len);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 40, seg_len);
        wr_u64(out.data + ph_off + (size_t)phnum * phentsize + 48, 4096);
        wr_u64(out.data + 32, ph_off);
        wr_u16(out.data + 56, phnum + 1);
    }
    {
        unsigned char patch[12];
        patch[0] = 0x48;
        patch[1] = 0xB8;
        wr_u64(patch + 2, cg.new_vaddr);
        patch[10] = 0xFF;
        patch[11] = 0xE0;
        for (i = 0; i < 12; i++) {
            out.data[main_off + i] = patch[i];
        }
    }
    {
        size_t embedded_start = out.len;
        cb_put(&out, core, core_len);
        if (tail_len > 0) {
            cb_put(&out, tmpl + csrc_pos, tail_len);
        }
        cb_u64(&out, (unsigned long long)embedded_start);
        cb_u64(&out, 0x52494C4C4E415431ULL);
    }

    result = out.data;
    *out_len = out.len;
    if (!ok) {
        free(result);
        result = NULL;
    }
    free(cg.code.data);
    free(cg.data.data);
    free(cg.relocs);
    free(cg.jobs);
    free(cg.fn_offsets);
    arena_free(&cvm.arena);
    return result;
}

/* -------------------------------------------------------------------------
 * Exported runtime helpers called by generated native code
 * ---------------------------------------------------------------------- */

void *rill_api_init(long argc, char **argv)
{
    VM *vm = xmalloc(sizeof(VM));
    vm_init(vm, argc > 0 ? (int)argc - 1 : 0, argc > 0 ? argv + 1 : argv);
    return vm;
}

void *rill_api_globals(void *vm_ptr)
{
    VM *vm = vm_ptr;
    return vm->globals;
}

long rill_api_finish(void *vm_ptr, void *value_ptr)
{
    VM *vm = vm_ptr;
    Value *value = value_ptr;
    int code;
    if (vm == NULL) {
        return 1;
    }
    if (vm->failed) {
        print_vm_error(vm);
        fflush(NULL);
        code = 1;
    } else {
        if (!vm->suppress_final) {
            char *text = value_to_string(vm, value, 1);
            fputs(text, stdout);
            fputc('\n', stdout);
        }
        fflush(NULL);
        code = vm->exit_code;
    }
    arena_free(&vm->arena);
    free(vm);
    return code;
}

void *rill_api_env_bind(void *vm_ptr, void *env_ptr, const char *name,
                        void *value_ptr)
{
    VM *vm = vm_ptr;
    return env_new(vm, (Env *)env_ptr, name, (Value *)value_ptr);
}

void *rill_api_env_get(void *vm_ptr, void *env_ptr, const char *name)
{
    VM *vm = vm_ptr;
    Value *v = env_lookup((Env *)env_ptr, name);
    if (v == NULL) {
        vm_error(vm, "runtime", 0, 0, "Undefined name '%s'.", name);
    }
    return v;
}

void *rill_api_num(void *vm_ptr, double x)
{
    return make_number((VM *)vm_ptr, x);
}

void *rill_api_str(void *vm_ptr, const char *data, long len)
{
    return make_string((VM *)vm_ptr, data, (size_t)len);
}

void *rill_api_list_new(void *vm_ptr, long n)
{
    VM *vm = vm_ptr;
    Value **items = NULL;
    long i;
    if (n > 0) {
        items = arena_alloc(&vm->arena, (size_t)n * sizeof(*items));
        for (i = 0; i < n; i++) {
            items[i] = NULL;
        }
    }
    return make_list(vm, items, (size_t)n);
}

void *rill_api_list_set(void *vm_ptr, void *list_ptr, long idx, void *value)
{
    Value *list = list_ptr;
    (void)vm_ptr;
    if (idx >= 0 && (size_t)idx < list->as.list.len) {
        list->as.list.items[idx] = value;
    }
    return list;
}

void *rill_api_record_new(void *vm_ptr, long n)
{
    VM *vm = vm_ptr;
    Field *fields = NULL;
    long i;
    if (n > 0) {
        fields = arena_alloc(&vm->arena, (size_t)n * sizeof(*fields));
        for (i = 0; i < n; i++) {
            fields[i].name = "";
            fields[i].value = NULL;
        }
    }
    return make_record(vm, fields, (size_t)n);
}

void *rill_api_record_set(void *vm_ptr, void *rec_ptr, long idx,
                          const char *name, void *value)
{
    Value *rec = rec_ptr;
    (void)vm_ptr;
    if (idx >= 0 && (size_t)idx < rec->as.record.len) {
        rec->as.record.fields[idx].name = name;
        rec->as.record.fields[idx].value = value;
    }
    return rec;
}

void *rill_api_closure_new(void *vm_ptr, void *env_ptr, NativeFn fn)
{
    VM *vm = vm_ptr;
    Value *v = val_new(vm, VAL_NATIVE_FN);
    v->as.native_fn.fn = fn;
    v->as.native_fn.env = env_ptr;
    return v;
}

void *rill_api_field(void *vm_ptr, void *obj_ptr, const char *name)
{
    VM *vm = vm_ptr;
    Value *obj = obj_ptr;
    size_t idx;
    if (obj->kind != VAL_RECORD) {
        vm_error(vm, "runtime", 0, 0,
                 "Only records have fields; got %s.", type_name(obj));
        return NULL;
    }
    idx = record_find(obj, name);
    if (idx == NO_INDEX) {
        vm_error(vm, "runtime", 0, 0, "Record has no field '%s'.", name);
        return NULL;
    }
    return obj->as.record.fields[idx].value;
}

void *rill_api_neg(void *vm_ptr, void *operand_ptr)
{
    VM *vm = vm_ptr;
    Value *operand = operand_ptr;
    if (operand->kind != VAL_NUMBER) {
        vm_error(vm, "runtime", 0, 0,
                 "Unary '-' needs a number, got %s.", type_name(operand));
        return NULL;
    }
    return make_number(vm, -operand->as.number);
}

void *rill_api_binary(void *vm_ptr, long op, void *left, void *right)
{
    return eval_binary((VM *)vm_ptr, (OpKind)op, left, right, 0, 0);
}

void *rill_api_call1(void *vm_ptr, void *fn_ptr, void *arg)
{
    VM *vm = vm_ptr;
    Value *result = apply_value(vm, fn_ptr, arg);
    if (vm->failed) {
        return NULL;
    }
    return result;
}

void rill_api_set_gov(void *vm_ptr, long which, double value)
{
    VM *vm = vm_ptr;
    if (which == 0) {
        vm->gov_malloc_limit = value;
    } else if (which == 1) {
        vm->gov_thread_limit = value;
    } else if (which == 2) {
        vm->gov_hardened = value;
    }
}

#ifndef RILL_NATIVE_RUNTIME
static char g_native_runtime_path[4096] = "native_runtime";

static int readable_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return 0;
    }
    (void)fclose(f);
    return 1;
}

static void set_native_runtime_path(const char *argv0)
{
    const char *slash = NULL;
    size_t i;
    size_t dlen;
    int n;
    char cand[4096];

    if (argv0 == NULL) {
        return;
    }
    for (i = 0; argv0[i] != '\0'; i++) {
        if (argv0[i] == '/') {
            slash = argv0 + i;
        }
    }
    if (slash == NULL) {
        return;
    }
    dlen = (size_t)(slash - argv0);
    n = snprintf(cand, sizeof(cand), "%.*s/../native_runtime", (int)dlen, argv0);
    if (n <= 0 || (size_t)n >= sizeof(cand) || !readable_file(cand)) {
        n = snprintf(cand, sizeof(cand), "%.*s/native_runtime", (int)dlen, argv0);
    }
    if (n > 0 && (size_t)n < sizeof(cand) && readable_file(cand)) {
        for (i = 0; i <= (size_t)n; i++) {
            g_native_runtime_path[i] = cand[i];
        }
    }
}
#endif

static unsigned char *read_self_template(size_t *out_len)
{
#ifdef RILL_NATIVE_RUNTIME
    unsigned char *data;
    size_t len = 0;
    data = read_file_bytes("/proc/self/exe", &len);
    if (data == NULL) {
        return NULL;
    }
    if (len >= 16 &&
        rd_u64(data + len - 8) == 0x52494C4C4E415431ULL) {
        size_t start = (size_t)rd_u64(data + len - 16);
        size_t end = len - 16;
        if (start < end && end - start >= 64 &&
            data[start] == 127 && data[start + 1] == 'E' &&
            data[start + 2] == 'L' && data[start + 3] == 'F') {
            unsigned char *copy = xmalloc(end - start + 1);
            size_t i;
            for (i = 0; i < end - start; i++) {
                copy[i] = data[start + i];
            }
            copy[end - start] = 0;
            free(data);
            *out_len = end - start;
            return copy;
        }
    }
    *out_len = len;
    return data;
#else
    return read_file_bytes(g_native_runtime_path, out_len);
#endif
}

static Value *bi_io_native_compile(VM *vm, Value **args)
{
    double flag;
    const Value *source;
    unsigned char *tmpl;
    unsigned char *out;
    size_t tmpl_len = 0;
    size_t out_len = 0;
    Value *list;

    if (!need_number(vm, args[0], "io_native_compile", &flag) ||
        (source = need_string(vm, args[1], "io_native_compile")) == NULL) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    tmpl = read_self_template(&tmpl_len);
    if (tmpl == NULL) {
        vm_error(vm, "native", 0, 0,
                 "cannot read the native runtime for compilation.");
        return NULL;
    }
    out = native_compile_program(vm, source->as.string.chars, tmpl,
                                 tmpl_len, &out_len);
    free(tmpl);
    if (out == NULL) {
        return NULL;
    }
    list = bytes_to_list(vm, out, out_len);
    free(out);
    return list;
}

static Value *bi_io_native_compile_linked(VM *vm, Value **args)
{
    double flag;
    double cxx;
    const Value *source;
    Value *libs;
    Value *link_args[3];
    Value *runtime_list;
    Value *out_list;
    unsigned char *tmpl;
    unsigned char *out;
    size_t tmpl_len;
    size_t out_len = 0;
    size_t i;

    if (!need_number(vm, args[0], "io_native_compile_linked", &flag) ||
        (source = need_string(vm, args[1], "io_native_compile_linked")) == NULL ||
        (libs = need_list(vm, args[2], "io_native_compile_linked")) == NULL ||
        !need_number(vm, args[3], "io_native_compile_linked", &cxx)) {
        return NULL;
    }
    if (flag == 0.0) {
        return make_list(vm, NULL, 0);
    }
    link_args[0] = args[0];
    link_args[1] = libs;
    link_args[2] = args[3];
    runtime_list = bi_io_link_runtime(vm, link_args);
    if (runtime_list == NULL) {
        return NULL;
    }
    if (runtime_list->kind != VAL_LIST) {
        vm_error(vm, "native", 0, 0, "link runtime did not return bytes.");
        return NULL;
    }
    tmpl_len = runtime_list->as.list.len;
    tmpl = xmalloc(tmpl_len ? tmpl_len : 1);
    for (i = 0; i < tmpl_len; i++) {
        Value *item = runtime_list->as.list.items[i];
        tmpl[i] = (unsigned char)(long)item->as.number;
    }
    out = native_compile_program(vm, source->as.string.chars, tmpl,
                                 tmpl_len, &out_len);
    free(tmpl);
    if (out == NULL) {
        return NULL;
    }
    out_list = bytes_to_list(vm, out, out_len);
    free(out);
    return out_list;
}

#ifdef RILL_NATIVE_RUNTIME
int main(int argc, char **argv)
{
    unsigned char *data;
    size_t len = 0;
    size_t at;
    const char *source;
    VM vm;
    int ok;

    data = read_file_bytes("/proc/self/exe", &len);
    if (data == NULL) {
        fputs("ballc: cannot read /proc/self/exe\n", stderr);
        return 1;
    }
    at = find_marker_from_end(data, len, RILL_NATIVE_MARKER,
                              RILL_NATIVE_MARKER_LEN);
    if (at == NO_INDEX) {
        fputs("ballc: no embedded BALL source\n", stderr);
        free(data);
        return 1;
    }
    source = (const char *)data + at + RILL_NATIVE_MARKER_LEN;
    vm_init(&vm, argc > 0 ? argc - 1 : 0, argc > 0 ? argv + 1 : argv);
    ok = run_source(&vm, source);
    if (!ok) {
        print_vm_error(&vm);
    }
    arena_free(&vm.arena);
    free(data);
    return ok ? vm.exit_code : 1;
}
#else
int main(int argc, char **argv)
{
    const char *source = NULL;
    const char *source_path = NULL;
    const char *file_name = NULL;
    const char *eval_source = NULL;
    char *owned = NULL;
    char *search_dirs[64];
    int nsearch = 0;
    const char *gov_files[64];
    int ngov = 0;
    char *governed = NULL;
    VM vm;
    int ok;
    int i = 1;
    int prog_argc = 0;
    char **prog_argv = NULL;

    if (argc == 5 && str_eq(argv[1], "--native-compile")) {
        unsigned char *tmpl = NULL;
        size_t tmpl_len = 0;
        unsigned char *out = NULL;
        size_t out_len = 0;
        char *src = read_file(argv[3]);
        FILE *f;
        tmpl = read_file_bytes(argv[2], &tmpl_len);
        if (src == NULL || tmpl == NULL) {
            fputs("ballc: cannot read native compile input\n", stderr);
            free(src);
            free(tmpl);
            return 1;
        }
        vm_init(&vm, 0, NULL);
        out = native_compile_program(&vm, src, tmpl, tmpl_len, &out_len);
        if (out == NULL) {
            print_vm_error(&vm);
            arena_free(&vm.arena);
            free(src);
            free(tmpl);
            return 1;
        }
        f = fopen(argv[4], "wb");
        if (f == NULL || fwrite(out, 1, out_len, f) != out_len ||
            fclose(f) != 0) {
            if (f != NULL) {
                fclose(f);
            }
            fputs("ballc: cannot write native output\n", stderr);
            ok = 0;
        } else {
            (void)chmod(argv[4], 0755);
            ok = 1;
        }
        arena_free(&vm.arena);
        free(out);
        free(src);
        free(tmpl);
        return ok ? 0 : 1;
    }

    set_native_runtime_path(argc > 0 ? argv[0] : NULL);
    while (i < argc) {
        const char *a = argv[i];
        if (str_eq(a, "-h") || str_eq(a, "--help")) {
            print_usage(stdout);
            return 0;
        }
        if (str_eq(a, "--governor")) {
            if (i + 1 >= argc || ngov >= 64) {
                print_usage(stderr);
                return 2;
            }
            gov_files[ngov++] = argv[i + 1];
            i += 2;
            continue;
        }
        if (str_eq(a, "-I") || str_eq(a, "--include-path")) {
            if (i + 1 >= argc || nsearch >= 64) {
                print_usage(stderr);
                return 2;
            }
            search_dirs[nsearch++] = argv[i + 1];
            i += 2;
            continue;
        }
        if (a[0] == '-' && a[1] == 'I' && a[2] != '\0') {
            if (nsearch >= 64) {
                print_usage(stderr);
                return 2;
            }
            search_dirs[nsearch++] = argv[i] + 2;
            i++;
            continue;
        }
        if (str_eq(a, "-e")) {
            if (i + 1 >= argc || file_name != NULL) {
                print_usage(stderr);
                return 2;
            }
            eval_source = argv[i + 1];
            i += 2;
            break;
        }
        if (str_eq(a, "--")) {
            if (i + 1 >= argc) {
                print_usage(stderr);
                return 2;
            }
            file_name = argv[i + 1];
            i += 2;
            break;
        }
        if (a[0] != '-') {
            file_name = a;
            i++;
            break;
        }
        print_usage(stderr);
        return 2;
    }
    prog_argc = argc - i;
    prog_argv = argv + i;
    if (eval_source != NULL) {
        source = eval_source;
    } else if (file_name != NULL) {
        owned = read_file(file_name);
        if (owned == NULL) {
            fputs("ballc: cannot read ", stderr);
            fputs(file_name, stderr);
            fputc('\n', stderr);
            return 1;
        }
        source = owned;
        source_path = file_name;
    } else {
        print_usage(stderr);
        return 2;
    }

    vm_init(&vm, prog_argc, prog_argv);
    vm.source_path = source_path;
    {
        int d;
        for (d = 0; d < nsearch; d++) {
            size_t dlen = strlen(search_dirs[d]);
            size_t k;
            vm.include_dirs[d] = xmalloc(dlen + 1);
            for (k = 0; k <= dlen; k++) {
                vm.include_dirs[d][k] = search_dirs[d][k];
            }
        }
        vm.n_include_dirs = nsearch;
    }
    if (ngov > 0) {
        StrBuf buf = {NULL, 0, 0};
        int d;
        for (d = 0; d < ngov; d++) {
            char *text = read_file(gov_files[d]);
            if (text == NULL) {
                fputs("ballc: cannot read governor ", stderr);
                fputs(gov_files[d], stderr);
                fputc('\n', stderr);
                free(buf.data);
                arena_free(&vm.arena);
                free(owned);
                return 1;
            }
            if (!c_append_governor_file(&vm, &buf, text, gov_files[d], 1)) {
                print_vm_error(&vm);
                free(text);
                free(buf.data);
                arena_free(&vm.arena);
                free(owned);
                return 1;
            }
            free(text);
        }
        sb_putn(&buf, source, strlen(source));
        sb_reserve(&buf, 1);
        buf.data[buf.len] = '\0';
        governed = buf.data;
    }
    ok = run_source(&vm, governed != NULL ? governed : source);
    if (!ok) {
        print_vm_error(&vm);
    }
    arena_free(&vm.arena);
    free(governed);
    free(owned);
    return ok ? vm.exit_code : 1;
}
#endif


