#!/usr/bin/env python3
"""Writes the type database the editor's inspector reads (EXE.types), from
the executable's DWARF debug info: every global variable with its address and
type, and every type they reach (structs, unions, arrays, enums, pointers,
base types, bitfields). Types repeated in many compile units are merged.

    port/tools/typedb.py build-pc/vagrantstory   ->  build-pc/vagrantstory.types

The inspector then shows the whole game state with the decomp's own names,
so it follows upstream's renames without hand-written descriptions.
Needs pyelftools (pip install pyelftools).

Format: one record per line, fields separated by tabs; type ids are numbers.
    T id kind size name [target] [count]   kind: base struct union enum ptr array func void
    M type name offset member_type [bit_offset bit_size]   (struct/union member)
    E type value name                                      (enumerator)
    G name address type
    P name ps1_address                                     (the global in the PS1 build)
Base type names keep their encoding as a prefix: s: signed, u: unsigned,
f: float, b: boolean.
"""
import os
import subprocess
import sys

try:
    from elftools.elf.elffile import ELFFile
except ImportError:
    print("typedb: pyelftools is missing (pip install pyelftools): no inspector types")
    sys.exit(0)

QUALIFIERS = ("DW_TAG_typedef", "DW_TAG_const_type", "DW_TAG_volatile_type",
              "DW_TAG_restrict_type", "DW_TAG_atomic_type")


def attr(die, name, default=None):
    a = die.attributes.get(name)
    return a.value if a is not None else default


def name_of(die):
    n = attr(die, "DW_AT_name")
    return n.decode("utf-8", "replace") if isinstance(n, bytes) else n


class Db:
    def __init__(self):
        self.ids = {}      # canonical key -> id
        self.lines = []    # T/M/E lines
        self.by_die = {}   # DIE offset -> id
        self.typedef_names = {}

    def type_of(self, die):
        t = die.attributes.get("DW_AT_type")
        return die.get_DIE_from_attribute("DW_AT_type") if t is not None else None

    def resolve(self, die, alias=None):
        """Type id of die (None = void). Typedefs and qualifiers are looked
        through; a typedef's name is kept on an unnamed struct/enum."""
        if die is None:
            return self.intern(("void",), "T\t{id}\tvoid\t0\tvoid")
        if die.offset in self.by_die:
            return self.by_die[die.offset]
        tag = die.tag
        if tag in QUALIFIERS:
            inner = self.type_of(die)
            if tag == "DW_TAG_typedef" and inner is not None and name_of(inner) is None:
                tid = self.resolve(inner, alias=name_of(die))
            else:
                tid = self.resolve(inner, alias)
            self.by_die[die.offset] = tid
            return tid
        size = attr(die, "DW_AT_byte_size", 0)
        name = name_of(die) or alias or ""
        if tag == "DW_TAG_base_type":
            enc = attr(die, "DW_AT_encoding", 0)
            prefix = {2: "b", 4: "f", 5: "s", 6: "s", 7: "u", 8: "u"}.get(enc, "u")
            key = ("base", prefix, name, size)
            tid = self.intern(key, "T\t{id}\tbase\t%d\t%s:%s" % (size, prefix, name))
        elif tag in ("DW_TAG_pointer_type", "DW_TAG_reference_type"):
            # Placeholder first: pointers can be recursive (struct node *next).
            target = self.type_of(die)
            tkey = self.short_key(target)
            key = ("ptr", tkey)
            if key in self.ids:
                tid = self.ids[key]
            else:
                tid = self.intern(key, None)
                self.by_die[die.offset] = tid
                tt = self.resolve(target)
                self.lines[self.line_index[tid]] = "T\t%d\tptr\t%d\t\t%d" % (tid, size or 4, tt)
        elif tag == "DW_TAG_array_type":
            elem = self.resolve(self.type_of(die))
            dims = []
            for sub in die.iter_children():
                if sub.tag == "DW_TAG_subrange_type":
                    if "DW_AT_count" in sub.attributes:
                        dims.append(attr(sub, "DW_AT_count"))
                    elif "DW_AT_upper_bound" in sub.attributes:
                        ub = attr(sub, "DW_AT_upper_bound")
                        dims.append(ub + 1 if isinstance(ub, int) else 0)
                    else:
                        dims.append(0)
            if not dims:
                dims = [0]
            # Multi-dimensional arrays become arrays of arrays.
            for count in reversed(dims[1:]):
                elem = self.array(elem, count)
            tid = self.array(elem, dims[0])
        elif tag in ("DW_TAG_structure_type", "DW_TAG_union_type", "DW_TAG_class_type"):
            kind = "union" if tag == "DW_TAG_union_type" else "struct"
            if attr(die, "DW_AT_declaration"):
                key = (kind, name, "decl")
                tid = self.intern(key, "T\t{id}\t%s\t0\t%s" % (kind, name))
            else:
                members = [m for m in die.iter_children() if m.tag == "DW_TAG_member"]
                sig = tuple((name_of(m), self.member_offset(m)) for m in members)
                key = (kind, name, size, sig)
                if key in self.ids:
                    tid = self.ids[key]
                else:
                    tid = self.intern(key, "T\t{id}\t%s\t%d\t%s" % (kind, size, name))
                    self.by_die[die.offset] = tid
                    for m in members:
                        mt = self.resolve(self.type_of(m))
                        line = "M\t%d\t%s\t%d\t%d" % (tid, name_of(m) or "", self.member_offset(m), mt)
                        bits = attr(m, "DW_AT_bit_size")
                        if bits is not None:
                            # DWARF 4+: data_bit_offset from the start of the
                            # struct; DWARF 2/3: bit_offset from the MSB of
                            # the storage unit (little-endian x86 here).
                            if "DW_AT_data_bit_offset" in m.attributes:
                                bo = attr(m, "DW_AT_data_bit_offset") - 8 * self.member_offset(m)
                            else:
                                unit = attr(m, "DW_AT_byte_size", 4)
                                bo = unit * 8 - attr(m, "DW_AT_bit_offset", 0) - bits
                            line += "\t%d\t%d" % (bo, bits)
                        self.lines.append(line)
        elif tag == "DW_TAG_enumeration_type":
            values = tuple((name_of(e), attr(e, "DW_AT_const_value"))
                           for e in die.iter_children() if e.tag == "DW_TAG_enumerator")
            key = ("enum", name, size, values)
            if key in self.ids:
                tid = self.ids[key]
            else:
                tid = self.intern(key, "T\t{id}\tenum\t%d\t%s" % (size, name))
                for n, v in values:
                    self.lines.append("E\t%d\t%d\t%s" % (tid, v, n))
        elif tag == "DW_TAG_subroutine_type":
            tid = self.intern(("func",), "T\t{id}\tfunc\t0\tfunction")
        else:
            tid = self.intern(("void",), "T\t{id}\tvoid\t0\tvoid")
        self.by_die[die.offset] = tid
        return tid

    def array(self, elem, count):
        return self.intern(("array", elem, count), "T\t{id}\tarray\t0\t\t%d\t%d" % (elem, count))

    def member_offset(self, m):
        loc = attr(m, "DW_AT_data_member_location", 0)
        if isinstance(loc, list):  # DW_OP_plus_uconst n
            return loc[1] if len(loc) > 1 else 0
        if "DW_AT_data_bit_offset" in m.attributes:
            return attr(m, "DW_AT_data_bit_offset") // 8
        return loc

    def short_key(self, die):
        """Key for a pointer's target without resolving it (recursion)."""
        while die is not None and die.tag in QUALIFIERS:
            if die.tag == "DW_TAG_typedef":
                inner = self.type_of(die)
                if inner is not None and name_of(inner) is None:
                    return ("named", name_of(die), inner.tag)
            die = self.type_of(die)
        if die is None:
            return ("void",)
        n = name_of(die)
        if n is not None:
            return ("named", n, die.tag, attr(die, "DW_AT_byte_size", 0))
        if die.tag in ("DW_TAG_pointer_type", "DW_TAG_reference_type"):
            return ("ptr", self.short_key(self.type_of(die)))
        return ("die", die.offset)

    def intern(self, key, line):
        if key in self.ids:
            return self.ids[key]
        tid = len(self.ids)
        self.ids[key] = tid
        if not hasattr(self, "line_index"):
            self.line_index = {}
        self.line_index[tid] = len(self.lines)
        self.lines.append(line.format(id=tid) if line else "")
        return tid


def location_address(die):
    loc = die.attributes.get("DW_AT_location")
    if loc is None or loc.form not in ("DW_FORM_exprloc", "DW_FORM_block1", "DW_FORM_block"):
        return None
    expr = loc.value
    if len(expr) == 5 and expr[0] == 0x03:  # DW_OP_addr (32-bit)
        return int.from_bytes(bytes(expr[1:5]), "little")
    if len(expr) == 9 and expr[0] == 0x03:
        return int.from_bytes(bytes(expr[1:9]), "little")
    return None


def read(exe, db, globals_):
    with open(exe, "rb") as f:
        elf = ELFFile(f)
        if not elf.has_dwarf_info():
            sys.exit("typedb: %s has no debug info" % exe)
        dwarf = elf.get_dwarf_info()
        for cu in dwarf.iter_CUs():
            for die in cu.get_top_DIE().iter_children():
                if die.tag != "DW_TAG_variable":
                    continue
                addr = location_address(die)
                if addr is None:
                    continue
                spec = die
                if "DW_AT_specification" in die.attributes:
                    spec = die.get_DIE_from_attribute("DW_AT_specification")
                elif "DW_AT_abstract_origin" in die.attributes:
                    spec = die.get_DIE_from_attribute("DW_AT_abstract_origin")
                name = name_of(spec)
                if not name:
                    continue
                if name in globals_ and globals_[name][0] != addr:
                    name = "%s@%s" % (name, name_of(cu.get_top_DIE()) or "?")  # file statics
                globals_[name] = (addr, db.resolve(db.type_of(spec)))


def ps1_addresses(exe):
    """name -> address of the globals of the PS1 build (build/data/**/*.elf,
    from `make`), for the inspector's PS1 column. D_8xxxxxxx names are their
    address. Missing build: none (the column stays empty)."""
    root = os.path.join(os.path.dirname(os.path.abspath(exe)), "..", "build", "data")
    found = {}
    for dirpath, _, files in os.walk(root):
        for f in files:
            if not f.endswith(".elf") or f.endswith(".sym.elf"):
                continue
            try:
                out = subprocess.run(["readelf", "-sW", os.path.join(dirpath, f)], capture_output=True,
                                     text=True, check=True).stdout
            except (OSError, subprocess.CalledProcessError):
                continue
            for line in out.splitlines():
                cols = line.split()
                if len(cols) >= 8 and cols[3] in ("OBJECT", "NOTYPE") and cols[6] not in ("ABS", "UND"):
                    found.setdefault(cols[7], int(cols[1], 16))
    return found


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    exe = sys.argv[1]
    db = Db()
    globals_ = {}
    # Debug sections compressed with zstd (the toolchain's default here) are
    # not readable by pyelftools: read a decompressed copy.
    plain = exe + ".types.tmp"
    subprocess.run(["objcopy", "--decompress-debug-sections", exe, plain], check=True)
    try:
        read(plain, db, globals_)
    finally:
        os.remove(plain)
    out = exe + ".types"
    with open(out, "w") as f:
        for line in db.lines:
            f.write(line + "\n")
        for name in sorted(globals_):
            addr, tid = globals_[name]
            f.write("G\t%s\t%d\t%d\n" % (name, addr, tid))
        ps1 = ps1_addresses(exe)
        matched = 0
        for name in sorted(globals_):
            a = ps1.get(name)
            if a is None and name.startswith("D_8") and len(name) == 10:
                try:
                    a = int(name[2:], 16)
                except ValueError:
                    a = None
            if a is not None:
                f.write("P\t%s\t%d\n" % (name, a))
                matched += 1
        print("typedb: %d globals with a PS1 address" % matched)
    print("typedb: %d globals, %d types -> %s" % (len(globals_), len(db.ids), out))


if __name__ == "__main__":
    main()
