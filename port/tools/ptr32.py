#!/usr/bin/env python3
"""Rewrites preprocessed game C for the 64-bit build: PS1 types and pointer sizes.

The game code was written for 32-bit pointers and a 32-bit `long`: structures
on the disc, in save data and in memory hold 4-byte pointers, and the code
converts pointers to and from `int` freely. The 64-bit build keeps all game
memory below 4 GB (PS1 RAM at 0x80000000, the program image at 0x80400000,
the game stack at 0x70000000), so every game pointer fits in 32 bits, and
this rewrite makes the game code see exactly the PS1 sizes:

  1. `long` is spelled `int` (outside system headers; `long long` stays).
  2. Every pointer type gets clang's `__ptr32 __uptr` (4 bytes, zero-extended
     when converted to a host pointer): struct fields, globals, locals,
     casts, sizeof. Layouts and int <-> pointer casts are then those of the
     32-bit build. Parameters and return values stay host pointers, so
     calls between the game and the platform layer (which is compiled with
     host pointers) agree on every prototype; pointers passed to `...` are
     converted to host pointers too.
  3. clang's __ptr32 support has gaps (crashes or errors in its code
     generator), worked around here so that __ptr32 is only ever a storage
     format:
     - every pointer that is dereferenced (*p, p->f, p[i]) or called is
       converted to a host pointer first, so memory is only reached through
       host pointers (clang cannot copy aggregates or call through __ptr32);
     - `c ? p : q` with pointers selects integers (it cannot select between
       a __ptr32 and a host pointer);
     - an address cannot initialise a __ptr32 in static data (nor in a
       local aggregate, which clang also emits as static data): those
       leaves are 0 in the data and assigned by a constructor (file scope),
       on first use (static locals) or right after the declaration (locals).
  4. File-scope static variables get __attribute__((used)): clang drops
     unused ones even at -O0, GCC (the 32-bit build) keeps them.

The 32-bit and 64-bit builds' layouts can be compared with the editor's
type database (port/tools/typedb.py): every game structure must match.

    ptr32.py IN.i OUT.i [clang args...]     (used by vs_cc.py --ptr32)
"""
import collections
import os
import re
import sys

try:
    import clang.cindex as ci
except ImportError:  # --long32 needs only respell_long
    ci = None

K = ci.CursorKind if ci else None
TYPE_KEYWORDS = {"void", "char", "short", "int", "long", "float", "double",
                 "signed", "unsigned", "_Bool", "__int128"}
QUALIFIERS = {"const", "volatile", "restrict", "__restrict", "__restrict__",
              "__const", "__volatile__"}
TAGS = {"struct", "union", "enum"}
PTR = " __ptr32 __uptr "

LINE_MARKER = re.compile(r'#\s*\d+\s+"([^"]*)"')
ROOT = os.path.realpath(os.path.join(os.path.dirname(__file__), "..", ".."))
LONG = re.compile(r'"(?:[^"\\\n]|\\.)*"|\'(?:[^\'\\\n]|\\.)*\'|\b(?:u_)?long\b(\s+(?:long|int|double)\b)?')


def in_repo(path):
    return path.startswith("<") or os.path.realpath(path).startswith(ROOT + os.sep)


def system_ranges(text):
    """Byte ranges [start, end) of the text that come from host system headers."""
    out, pos, start = [], 0, None
    for line in text.encode("utf-8", errors="surrogateescape").splitlines(keepends=True):
        m = LINE_MARKER.match(line.decode("utf-8", errors="surrogateescape"))
        if m:
            sysh = not in_repo(m.group(1))
            if sysh and start is None:
                start = pos
            elif not sysh and start is not None:
                out.append((start, pos))
                start = None
        pos += len(line)
    if start is not None:
        out.append((start, pos))
    return out


def respell_long(text, host=False):
    """`long` -> `int` on lines from the repository's files (the game, the
    PsyQ headers, the port's headers), never in the host's system headers.
    host: the platform layer, which also sees glibc's 64-bit u_long; the
    PsyQ one is spelled psx_u_long there."""
    out, system = [], False
    for line in text.splitlines(keepends=True):
        m = LINE_MARKER.match(line)
        if m:
            system = not in_repo(m.group(1))
            out.append(line)
            continue
        if system or "long" not in line:
            out.append(line)
            continue

        def sub(mo):
            s = mo.group(0)
            if s[0] in "\"'":
                return s
            if s == "u_long":
                return "psx_u_long" if host else s
            nxt = mo.group(1)
            if nxt is None:
                return "int"
            word = nxt.split()[0]
            if word == "long" or word == "double":
                return s  # long long / long double keep their size
            return "int"  # long int
        out.append(LONG.sub(sub, line))
    return "".join(out)


Tok = collections.namedtuple("Tok", "kind start end spelling")


def is_type_token(toks, i, star_types, typedefs):
    """Whether toks[i] ends a type: a `*` after it is a pointer declarator."""
    while i >= 0 and toks[i].spelling in QUALIFIERS:
        i -= 1
    if i < 0:
        return False
    t = toks[i]
    s = t.spelling
    if s == "*":
        return i in star_types
    if t.kind == ci.TokenKind.KEYWORD:
        return s in TYPE_KEYWORDS
    if t.kind == ci.TokenKind.IDENTIFIER:
        if i > 0 and toks[i - 1].spelling in TAGS:
            return True
        return s in typedefs
    if s == ")":
        # __typeof__(...) * : find the matching parenthesis
        depth, j = 0, i
        while j >= 0:
            if toks[j].spelling == ")":
                depth += 1
            elif toks[j].spelling == "(":
                depth -= 1
                if depth == 0:
                    break
            j -= 1
        return j > 0 and toks[j - 1].spelling in ("__typeof__", "typeof", "__typeof")
    return False


def find_stars(toks, typedefs):
    """Indices of `*` tokens that are pointer declarators (not product or
    dereference)."""
    stars = set()
    for i, t in enumerate(toks):
        if t.spelling != "*":
            continue
        j = i - 1
        # `(*name)` / `(*)`: a declarator in parentheses after a type
        if j >= 0 and toks[j].spelling == "(":
            if is_type_token(toks, j - 1, stars, typedefs):
                stars.add(i)
            continue
        if is_type_token(toks, j, stars, typedefs):
            stars.add(i)
    return stars


def has_pointer(t, seen=None):
    t = t.get_canonical()
    k = t.kind
    if k in (ci.TypeKind.POINTER,):
        return True
    if k in (ci.TypeKind.CONSTANTARRAY, ci.TypeKind.INCOMPLETEARRAY):
        return has_pointer(t.element_type, seen)
    if k == ci.TypeKind.RECORD:
        seen = seen or set()
        d = t.get_declaration()
        key = d.hash
        if key in seen:
            return False
        seen.add(key)
        return any(has_pointer(f.type, seen) for f in d.type.get_fields())
    return False


def is_pointer(t):
    return t.get_canonical().kind == ci.TypeKind.POINTER


def returns_pointer(t):
    """A pointer (or array of pointers) to a function that returns a pointer."""
    t = t.get_canonical()
    while t.kind in (ci.TypeKind.CONSTANTARRAY, ci.TypeKind.INCOMPLETEARRAY):
        t = t.element_type.get_canonical()
    if t.kind != ci.TypeKind.POINTER:
        return False
    f = t.get_pointee().get_canonical()
    return f.kind in (ci.TypeKind.FUNCTIONPROTO, ci.TypeKind.FUNCTIONNOPROTO) and \
        is_pointer(f.get_result())


# E -> a host (address space 0) pointer with E's value, E evaluated once.
WRAP_PRE = "({ __auto_type __vs_p = ("
WRAP_POST = "); (__typeof_unqual__(*__vs_p) *)(unsigned long long)__vs_p; })"


def rewrite(text, args):
    """The rewritten preprocessed text, or None after printing errors."""
    text = respell_long(text)
    data = text.encode("utf-8", errors="surrogateescape")
    name = "ptr32_input.i"
    index = ci.Index.create()
    tu = index.parse(name, args=["-x", "cpp-output"] + args,
                     unsaved_files=[(name, data)],
                     options=ci.TranslationUnit.PARSE_INCOMPLETE)
    errors = [d for d in tu.diagnostics if d.severity >= ci.Diagnostic.Error]
    for d in errors[:20]:
        sys.stderr.write("ptr32: %s\n" % d)
    if errors:
        return None

    # Spellings from the bytes: string literals hold the game's text
    # encoding, not UTF-8.
    toks = []
    for t in tu.get_tokens(extent=tu.cursor.extent):
        e = t.extent
        a, b = e.start.offset, e.end.offset
        toks.append(Tok(t.kind, a, b, data[a:b].decode("utf-8", errors="surrogateescape")))
    typedefs = set()
    calls, inits, derefs, conds, varargs = [], [], [], [], []
    native = set()  # `*` tokens of parameters and return values
    keep = set()  # starts of file-scope static variable declarations
    at_tok = {t.start: i for i, t in enumerate(toks)}

    def fn_return_star(c):
        """In `R* (*name)(...)` (also with [N] after name): the `*` of R."""
        i = at_tok.get(c.location.offset)
        if i is None:
            return None
        depth, j = 0, i - 1
        while j >= 0:  # back to the `(` that opens name's group
            sp = toks[j].spelling
            if sp == ")":
                depth += 1
            elif sp == "(":
                if depth == 0:
                    break
                depth -= 1
            j -= 1
        k2 = j - 1
        while k2 >= 0 and toks[k2].spelling in QUALIFIERS:
            k2 -= 1
        if k2 >= 0 and toks[k2].spelling == "*" and toks[k2].start >= c.extent.start.offset:
            return k2
        return None

    def top_star(c, name_off):
        """The token index of the outermost `*` of a parameter's or a
        function's declared type (the pointer the call passes or returns)."""
        a = c.extent.start.offset
        b = name_off if name_off is not None else c.extent.end.offset
        skip = [(p.extent.start.offset, p.extent.end.offset)
                for p in c.get_children() if p.kind == K.PARM_DECL]
        i = at_tok.get(a)
        if i is None:
            return None
        depth, cands = 0, []
        while i < len(toks) and toks[i].start < b:
            t = toks[i]
            if t.spelling == "(":
                depth += 1
            elif t.spelling == ")":
                depth -= 1
            elif t.spelling == "*" and not any(x <= t.start < y for x, y in skip):
                cands.append((depth, i))
            i += 1
        if not cands:
            return None
        if name_off is not None:
            same = [j for d, j in cands if d == depth]
            return same[-1] if same else None
        low = min(d for d, j in cands)
        return [j for d, j in cands if d == low][-1]

    def walk(c, fn_depth):
        k = c.kind
        if k == K.TYPEDEF_DECL:
            typedefs.add(c.spelling)
        elif k == K.CALL_EXPR and fn_depth:
            kids = list(c.get_children())
            if kids:
                callee = kids[0]
                ref = callee.referenced
                ext = callee.extent
                direct = ref is not None and ref.kind == K.FUNCTION_DECL and \
                    ext.end.offset - ext.start.offset == len(ref.spelling)
                if not direct:
                    calls.append((ext.start.offset, ext.end.offset))
                ft = callee.type.get_canonical()
                if ft.kind == ci.TypeKind.POINTER:
                    ft = ft.get_pointee()
                if ft.kind == ci.TypeKind.FUNCTIONPROTO and ft.is_function_variadic():
                    fixed = len(list(ft.argument_types()))
                    for arg in kids[1 + fixed:]:
                        if is_pointer(arg.type):
                            varargs.append(arg)
        elif k == K.MEMBER_REF_EXPR and fn_depth:
            kids = list(c.get_children())
            if kids:
                base = kids[0]
                sep = data[base.extent.end.offset:c.location.offset].strip()
                if sep == b"->" and is_pointer(base.type):
                    derefs.append(base)
        elif k == K.ARRAY_SUBSCRIPT_EXPR and fn_depth:
            for ch in c.get_children():
                if is_pointer(ch.type):
                    derefs.append(ch)
                    break
        elif k == K.UNARY_OPERATOR and fn_depth:
            kids = list(c.get_children())
            if kids and data[c.extent.start.offset:c.extent.start.offset + 1] == b"*" \
                    and is_pointer(kids[0].type):
                derefs.append(kids[0])
        elif k == K.CONDITIONAL_OPERATOR and fn_depth and is_pointer(c.type):
            kids = list(c.get_children())
            if len(kids) == 3:
                conds.append((c, kids[1], kids[2]))
        elif k == K.PARM_DECL and is_pointer(c.type):
            i = top_star(c, c.location.offset if c.spelling else None)
            if i is not None:
                native.add(i)
        elif k == K.FUNCTION_DECL and is_pointer(c.result_type):
            i = top_star(c, c.location.offset)
            if i is not None:
                native.add(i)
        elif k == K.VAR_DECL:
            if fn_depth == 0 and c.storage_class == ci.StorageClass.STATIC:
                keep.add(c.extent.start.offset)
            init = None
            for ch in c.get_children():
                # the initializer follows `=` (other expressions are array sizes)
                if ch.kind.is_expression() and \
                        data[max(0, ch.extent.start.offset - 256):ch.extent.start.offset].rstrip().endswith(b"="):
                    init = ch
            static = fn_depth == 0 or c.storage_class == ci.StorageClass.STATIC
            # clang turns constant aggregate initializers of locals into
            # static data too
            if init is not None and has_pointer(c.type) and \
                    (static or init.kind == K.INIT_LIST_EXPR):
                inits.append((c, init, fn_depth if static else -1))
        if k in (K.VAR_DECL, K.FIELD_DECL, K.TYPEDEF_DECL, K.PARM_DECL) and c.spelling \
                and returns_pointer(c.type if k != K.TYPEDEF_DECL else c.underlying_typedef_type):
            # `R* (*name)(...)`: the function type's returned pointer
            i = fn_return_star(c)
            if i is not None:
                native.add(i)
        d = fn_depth + (1 if k == K.FUNCTION_DECL and c.is_definition() else 0)
        for ch in c.get_children():
            walk(ch, d)

    walk(tu.cursor, 0)

    # (offset, group, order, remove_len, insert). At one offset the text
    # comes out in (group, order) order: the ends of wrapped expressions
    # (inner first), then removals and `__ptr32`, then the starts of wrapped
    # expressions (outer first).
    edits = []

    def add(off, rem, ins, group=1):
        n = len(edits)
        edits.append((off, group, -n if group == 0 else n, rem, ins))

    sysr = system_ranges(text)

    def in_system(off):
        return any(a <= off < b for a, b in sysr)
    for i in find_stars(toks, typedefs) - native:
        off = toks[i].end
        if not in_system(off):
            add(off, 0, PTR)
    # clang drops unused static variables even at -O0 (GCC keeps them): the
    # decomp's unused data would be missing from the editor's globals and
    # from edit layers that name it.
    for off in keep:
        if not in_system(off):
            add(off, 0, "__attribute__((used)) ", 2)
    # Every pointer that is dereferenced (*p, p->f, p[i]) or called is turned
    # into a host pointer first: clang cannot copy aggregates or call through
    # __ptr32 pointers, so memory is only reached through host pointers.
    wraps = [(d.extent.start.offset, d.extent.end.offset, 1, WRAP_PRE, WRAP_POST)
             for d in derefs] + [(a, b, 1, WRAP_PRE, WRAP_POST) for a, b in calls]
    # `c ? p : q` with pointers: clang cannot select between a __ptr32 and a
    # host pointer, so both are selected as integers.
    for c, x, y in conds:
        xt = data[x.extent.start.offset:x.extent.end.offset].decode("utf-8", errors="surrogateescape")
        yt = data[y.extent.start.offset:y.extent.end.offset].decode("utf-8", errors="surrogateescape")
        wraps.append((c.extent.start.offset, c.extent.end.offset, 0,
                      "((__typeof__(0 ? (%s) : (%s)))(" % (xt, yt), "))"))
        for e in (x, y):
            wraps.append((e.extent.start.offset, e.extent.end.offset, 0,
                          "(unsigned long long)(", ")"))
    # Pointers passed to `...` (printf): host pointers, 8 bytes in the slot.
    for e in varargs:
        wraps.append((e.extent.start.offset, e.extent.end.offset, 0,
                      "((void*)(unsigned long long)(", "))"))
    # outer expressions first, so their starts come before inner ones
    for a, b, pri, pre, post in sorted(set(wraps), key=lambda w: (w[0], -w[1], w[2])):
        add(a, 0, pre, 2)
        add(b, 0, post, 0)

    def render(lo, hi, drop):
        """data[lo:hi] with the edits inside it applied; those edits are
        then dropped from the list."""
        part = bytearray(data[lo:hi])
        inside = [e for e in edits if lo <= e[0] <= hi and (e[0] < hi or e[3] == 0)]
        for off, group, order, rem, ins in sorted(inside, key=lambda e: e[:3], reverse=True):
            part[off - lo:off - lo + rem] = ins.encode("utf-8", errors="surrogateescape")
        if drop:
            for e in inside:
                edits.remove(e)
        return part.decode("utf-8", errors="surrogateescape")

    def needs_runtime(e):
        """An address of a function, an object or a string literal."""
        for d in e.walk_preorder():
            if d.kind == K.STRING_LITERAL:
                return True
            if d.kind == K.DECL_REF_EXPR and d.referenced is not None and \
                    d.referenced.kind in (K.FUNCTION_DECL, K.VAR_DECL):
                return True
        return False

    def leaves(e, t, path, out):
        """The pointer leaves of an initializer that hold addresses."""
        ct = t.get_canonical()
        if e.kind == K.INIT_LIST_EXPR:
            kids = list(e.get_children())
            if ct.kind in (ci.TypeKind.CONSTANTARRAY, ci.TypeKind.INCOMPLETEARRAY):
                for i, k in enumerate(kids):
                    leaves(k, ct.element_type, "%s[%d]" % (path, i), out)
            elif ct.kind == ci.TypeKind.RECORD:
                fields = [f for f in ct.get_fields() if f.spelling or not f.is_bitfield()]
                if ct.get_declaration().kind == K.UNION_DECL:
                    fields = fields[:1]
                for k, f in zip(kids, fields):
                    leaves(k, f.type, "%s.%s" % (path, f.spelling), out)
            elif kids:
                leaves(kids[0], t, path, out)
            return
        if is_pointer(t) and needs_runtime(e):
            out.append((path, e))

    for n, (c, init, depth) in enumerate(inits):
        var = c.spelling
        found = []
        leaves(init, c.type, var, found)
        if not found:
            continue
        stmts = []
        for path, e in found:
            a, b = e.extent.start.offset, e.extent.end.offset
            stmts.append("%s = (%s);" % (path, render(a, b, True)))
            add(a, b - a, "0")
        body = " ".join(stmts)
        semi = data.find(b";", init.extent.end.offset)
        if depth < 0:
            add(semi + 1, 0, " " + body)
        elif depth == 0:
            # on the same line: the lines after keep their numbers
            add(semi + 1, 0, " static void __attribute__((constructor)) "
                "__vs_ptr32_init_%d(void) { %s }" % (n, body))
        else:
            add(semi + 1, 0, " static char __vs_ptr32_done_%d; if (!__vs_ptr32_done_%d) "
                "{ __vs_ptr32_done_%d = 1; %s }" % (n, n, n, body))

    if os.environ.get("VS_PTR32_STATS"):
        sys.stderr.write("ptr32: %d pointer types, %d dereferences, %d indirect calls, "
                         "%d static initialisers\n" % (sum(1 for e in edits if e[4] == PTR),
                                                       len(derefs), len(calls), len(inits)))
    return render(0, len(data), False)


def main(argv):
    src, dst, args = argv[0], argv[1], argv[2:]
    out = rewrite(open(src, encoding="utf-8", errors="surrogateescape").read(), args)
    if out is None:
        return 1
    open(dst, "w", encoding="utf-8", errors="surrogateescape").write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
