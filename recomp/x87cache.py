"""x87 stack caching for the generated C (used by gen.py).

The lifter writes x87 instructions against the in-memory register stack: ST(i) is
c->st[(c->top + i) & 7], fpush/fpop move c->top and the empty-tag bits. Because the
index is dynamic, the C compiler keeps every value in memory.

Within a run of straight-line code (no jump target inside, no branch, call or return),
the stack depth relative to the run's start is known at generation time. A run is
therefore emitted as:
    { const uint32_t T_ = c->top; double S_0 = c->st[T_ & 7], ...;   (slots read first)
      ... ST(i) -> S_<(d + i) & 7>, fpush -> S_<d - 1> = v, fpop -> d + 1 ...
      c->st[(T_ + r) & 7] = S_r; ...; c->top = (T_ + d) & 7; tag bits updated }
with the same final state as the per-instruction code. Instructions that look at the
stack as a whole (fstsw, fxam, ffree, fsave, ...) end a run and keep the old code.
"""
import re

# lifted text that uses the stack registers directly: never inside a run
EXCLUDE = ("c->top", "c->tagempty", "c->st", "fstsw(", "fxam(", "fprem", "fninit(", "fldenv(", "fnstenv(", "frstor(", "fnsave(")
TOKEN = re.compile(r'ST\((\d)\)|fpush\(c, |fpop\(c\)')


def cacheable(text):
    return not any(x in text for x in EXCLUDE)


class Run:
    def __init__(self):
        self.lines = []        # emitted text of the run, in order
        self.d = 0             # current depth offset: ST(0) is slot d
        self.defined = set()   # slots holding a value in a local (loaded or written)
        self.load = []         # slots to load at the start, in first-use order
        self.used = set()      # slots to store back
        self.tag = {}          # slot -> True (empty) / False (in use): last tag event
        self.has_x87 = False

    def slot(self, i):
        r = (self.d + i) & 7
        if r not in self.defined:
            self.defined.add(r)
            self.load.append(r)
        self.used.add(r)
        return f"S_{r}"

    def push(self):
        self.d = (self.d - 1) & 7
        r = self.d
        self.defined.add(r)
        self.used.add(r)
        self.tag[r] = False
        return f"S_{r}"

    def pop(self):
        self.tag[self.d] = True
        self.d = (self.d + 1) & 7

    def translate(self, text):
        """rewrite one instruction's lifted text in terms of the run's locals"""
        out, pos = [], 0
        while True:
            m = TOKEN.search(text, pos)
            if not m:
                out.append(text[pos:])
                return "".join(out)
            out.append(text[pos:m.start()])
            tok = m.group(0)
            if tok.startswith("ST("):
                out.append(self.slot(int(m.group(1))))
                pos = m.end()
            elif tok == "fpop(c)":
                self.pop()
                out.append("(void)0")
                pos = m.end()
            else:  # fpush(c, <expr>): the expression is evaluated before the push
                depth, j = 1, m.end()
                while depth:
                    if text[j] == '(':
                        depth += 1
                    elif text[j] == ')':
                        depth -= 1
                    j += 1
                inner = self.translate(text[m.end():j - 1])
                out.append(f"{self.push()} = ({inner})")
                pos = j

    def fxch(self, k):
        a, b = self.slot(0), self.slot(k)
        self.tag[self.d] = False
        self.tag[(self.d + k) & 7] = False
        return f"{{ double t = {a}; {a} = {b}; {b} = t; }}"

    def add_x87(self, text):
        self.has_x87 = True
        self.lines.append(self.translate(text))

    def add_fxch(self, k):
        self.has_x87 = True
        self.lines.append(self.fxch(k))

    def add_plain(self, text):
        self.lines.append(text)

    def emit(self):
        if not self.has_x87:
            return " ".join(self.lines)
        pro = ["{ const uint32_t T_ = c->top;"]
        for r in range(8):
            if r in self.load:
                pro.append(f"double S_{r} = c->st[(T_ + {r}u) & 7];")
            elif r in self.used:
                pro.append(f"double S_{r};")
        epi = [f"c->st[(T_ + {r}u) & 7] = S_{r};" for r in sorted(self.used)]
        if self.d:
            epi.append(f"c->top = (T_ + {self.d}u) & 7;")
        setm = sum(1 << r for r, e in self.tag.items() if e)
        clrm = sum(1 << r for r, e in self.tag.items() if not e)
        if setm or clrm:
            # relative slot masks rotated to physical registers by T_
            rot = lambda m: f"((({m}u << T_) | ({m}u >> (8 - T_))) & 0xffu)"
            expr = "c->tagempty"
            if clrm:
                expr = f"({expr} & ~{rot(clrm)})"
            if setm:
                expr = f"({expr} | {rot(setm)})"
            epi.append(f"c->tagempty = {expr};")
        return " ".join(pro + self.lines + epi + ["}"])
