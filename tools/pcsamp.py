#!/usr/bin/env python3
"""Read T:pcsamp.bin (WSX_PMCPROF, WarpOS/wos_sys.c) and report where the
translated code's time goes.

    pcsamp.py pcsamp.bin [WiiStation.debug.elf] [--top N] [--dump N]

File: "PCS1", count, wos_log, code buffer start, size; count x (pc, lr);
blocks: n, n x (PSX pc, host code); code: used, bytes; RAM: size, bytes.
"""
import bisect, collections, struct, subprocess, sys, tempfile

OBJDUMP = "/opt/ppc-amigaos/bin/ppc-amigaos-objdump"
ADDR2LINE = "/opt/ppc-amigaos/bin/ppc-amigaos-addr2line"


def read(path):
    d = open(path, "rb").read()
    magic, n, wlog, cbase, csize = struct.unpack_from(">5I", d, 0)
    assert magic == 0x50435331, "not a pcsamp.bin"
    o = 20
    samples = [struct.unpack_from(">2I", d, o + 8 * i) for i in range(n)]
    o += 8 * n
    nb, = struct.unpack_from(">I", d, o); o += 4
    blocks = sorted(struct.unpack_from(">2I", d, o + 8 * i) for i in range(nb))
    o += 8 * nb
    code = ram = b""
    if o < len(d):
        used, = struct.unpack_from(">I", d, o); o += 4
        code = d[o:o + used]; o += used
        rs, = struct.unpack_from(">I", d, o); o += 4
        ram = d[o:o + rs]
    return dict(n=n, wlog=wlog, cbase=cbase, csize=csize, samples=samples,
                blocks=blocks, code=code, ram=ram)


# --- a small R3000 disassembler: enough to read a block -------------------
R = ["zero", "at", "v0", "v1", "a0", "a1", "a2", "a3", "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7",
     "s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "t8", "t9", "k0", "k1", "gp", "sp", "fp", "ra"]
SPECIAL = {0: "sll", 2: "srl", 3: "sra", 4: "sllv", 6: "srlv", 7: "srav", 8: "jr", 9: "jalr", 12: "syscall",
           13: "break", 16: "mfhi", 17: "mthi", 18: "mflo", 19: "mtlo", 24: "mult", 25: "multu", 26: "div",
           27: "divu", 32: "add", 33: "addu", 34: "sub", 35: "subu", 36: "and", 37: "or", 38: "xor", 39: "nor",
           42: "slt", 43: "sltu"}
BASIC = {2: "j", 3: "jal", 4: "beq", 5: "bne", 6: "blez", 7: "bgtz", 8: "addi", 9: "addiu", 10: "slti",
         11: "sltiu", 12: "andi", 13: "ori", 14: "xori", 15: "lui", 16: "cop0", 18: "cop2", 32: "lb", 33: "lh",
         34: "lwl", 35: "lw", 36: "lbu", 37: "lhu", 38: "lwr", 40: "sb", 41: "sh", 42: "swl", 43: "sw",
         46: "swr", 50: "lwc2", 58: "swc2"}


def mips(w, pc):
    op, rs, rt, rd, sa, fn = w >> 26, (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31, (w >> 6) & 31, w & 63
    imm = w & 0xffff
    simm = imm - 0x10000 if imm & 0x8000 else imm
    if w == 0:
        return "nop"
    if op == 0:
        m = SPECIAL.get(fn, "special%d" % fn)
        if fn in (0, 2, 3):
            return "%s %s,%s,%d" % (m, R[rd], R[rt], sa)
        if fn in (8,):
            return "jr %s" % R[rs]
        if fn in (24, 25, 26, 27):
            return "%s %s,%s" % (m, R[rs], R[rt])
        if fn in (16, 18):
            return "%s %s" % (m, R[rd])
        return "%s %s,%s,%s" % (m, R[rd], R[rs], R[rt])
    if op == 1:
        return "%s %s,%08x" % (["bltz", "bgez"][rt & 1], R[rs], pc + 4 + simm * 4)
    m = BASIC.get(op, "op%d" % op)
    if op in (2, 3):
        return "%s %08x" % (m, (pc & 0xf0000000) | ((w & 0x3ffffff) << 2))
    if op in (4, 5):
        return "%s %s,%s,%08x" % (m, R[rs], R[rt], pc + 4 + simm * 4)
    if op in (6, 7):
        return "%s %s,%08x" % (m, R[rs], pc + 4 + simm * 4)
    if op == 15:
        return "lui %s,0x%x" % (R[rt], imm)
    if op >= 32:
        return "%s %s,%d(%s)" % (m, R[rt] if op < 50 else "c2r%d" % rt, simm, R[rs])
    if op in (16, 18):
        return "%s %07x" % (m, w & 0x3ffffff)
    return "%s %s,%s,%d" % (m, R[rt], R[rs], simm)


def is_branch(w):
    op = w >> 26
    return op in (1, 2, 3, 4, 5, 6, 7) or (op == 0 and (w & 63) in (8, 9))


def psx_block(ram, pc, maxn=256):
    """The PSX instructions of a block: to its first branch and delay slot."""
    out = []
    a = pc & 0x1fffff
    for i in range(maxn):
        if a + 4 > len(ram):
            break
        w, = struct.unpack_from("<I", ram, a)
        out.append((pc + 4 * i, w))
        a += 4
        if len(out) >= 2 and is_branch(out[-2][1]):
            break
    return out


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    top = int(next((a.split("=")[1] for a in sys.argv if a.startswith("--top=")), 25))
    dump = int(next((a.split("=")[1] for a in sys.argv if a.startswith("--dump=")), 0))
    p = read(args[0])
    elf = args[1] if len(args) > 1 else None
    cb, ce = p["cbase"], p["cbase"] + p["csize"]
    hosts = [h for _, h in p["blocks"]]
    by_host = sorted((h, pc) for pc, h in p["blocks"])
    hstarts = [h for h, _ in by_host]
    used_end = cb + len(p["code"])

    inbuf = [s for s in p["samples"] if cb <= s[0] < ce]
    n = p["n"]
    print("%d samples; %.1f%% in the code buffer (translated code and stubs)" % (n, 100.0 * len(inbuf) / n))
    print("blocks %d, code buffer used %d KB of %d KB" % (len(by_host), len(p["code"]) // 1024, p["csize"] // 1024))

    # samples per block; a block runs to the next block's start
    per = collections.Counter()
    stub = 0
    lines = collections.Counter()      # 32-byte lines hit
    for pc, lr in inbuf:
        lines[pc >> 5] += 1
        i = bisect.bisect_right(hstarts, pc) - 1
        if i < 0:
            stub += 1
            continue
        per[i] += 1
    print("%.1f%% in the shared stubs before the first block" % (100.0 * stub / n))
    # footprint: lines that hold 90% / 99% of the in-buffer samples
    tot = sum(lines.values())
    acc = 0
    for k, (ln, c) in enumerate(lines.most_common()):
        acc += c
        if acc >= 0.5 * tot and "f50" not in locals():
            f50 = k + 1
        if acc >= 0.9 * tot and "f90" not in locals():
            f90 = k + 1
        if acc >= 0.99 * tot:
            f99 = k + 1
            break
    print("translated-code footprint: 50%% of its samples in %d KB, 90%% in %d KB, 99%% in %d KB (32 KB L1)"
          % (f50 * 32 // 1024, f90 * 32 // 1024, f99 * 32 // 1024))

    # code expansion over all blocks
    tot_h = tot_p = 0
    sizes = []
    for i, (h, pc) in enumerate(by_host):
        end = hstarts[i + 1] if i + 1 < len(hstarts) else used_end
        hs = (end - h) // 4
        ps = len(psx_block(p["ram"], pc)) if p["ram"] else 0
        if 0 < hs < 4096 and ps:
            tot_h += hs; tot_p += ps
            sizes.append((hs, ps))
    if tot_p:
        print("host instructions per PSX instruction, all blocks: %.2f (%d / %d)" % (tot_h / tot_p, tot_h, tot_p))

    # samples outside the code buffer: C functions
    if elf:
        outside = collections.Counter(s[0] for s in p["samples"] if not cb <= s[0] < ce)
        syms = sym_table(elf, p["wlog"])
        fc = collections.Counter()
        for a, c in outside.items():
            fc[sym_of(syms, a)] += c
        print("\ntop C functions (outside the code buffer):")
        for f, c in fc.most_common(top):
            print("  %5.1f%%  %s" % (100.0 * c / n, f))

    print("\ntop blocks (samples %, PSX pc, host instructions, PSX instructions, ratio):")
    hot = per.most_common(top)
    for i, c in hot:
        h, pc = by_host[i]
        end = hstarts[i + 1] if i + 1 < len(hstarts) else used_end
        hs = (end - h) // 4
        ps = len(psx_block(p["ram"], pc)) if p["ram"] else 0
        print("  %5.2f%%  %08x  host %4d  psx %3d  %.1f" % (100.0 * c / n, pc, hs, ps, hs / ps if ps else 0))
    for i, c in hot[:dump]:
        h, pc = by_host[i]
        end = hstarts[i + 1] if i + 1 < len(hstarts) else used_end
        dump_block(p, h, end, pc)


def sym_table(elf, wlog):
    out = subprocess.run(["/opt/ppc-amigaos/bin/ppc-amigaos-nm", "-n", elf], capture_output=True, text=True).stdout
    syms = []
    base = None
    for ln in out.splitlines():
        parts = ln.split()
        if len(parts) == 3 and parts[1] in "tTwW":
            syms.append((int(parts[0], 16), parts[2]))
            if parts[2] == "wos_log":
                base = int(parts[0], 16)
    delta = wlog - base if base is not None else 0
    syms = sorted((a + delta, s) for a, s in syms)
    hdr = subprocess.run([OBJDUMP, "-h", elf], capture_output=True, text=True).stdout
    for ln in hdr.splitlines():
        f = ln.split()
        if len(f) > 3 and f[1] == ".text":
            syms.append((delta + int(f[3], 16) + int(f[2], 16), None))   # the end of .text
    return sorted(syms, key=lambda x: x[0])


def sym_of(syms, a):
    i = bisect.bisect_right([s[0] for s in syms], a) - 1
    if i >= 0 and syms[i][1]:
        return syms[i][1]
    return "outside the exe, %07xxx" % (a >> 8)


def dump_block(p, h, end, pc):
    print("\n=== block %08x at host %08x (%d host instructions) ===" % (pc, h, (end - h) // 4))
    for a, w in psx_block(p["ram"], pc):
        print("  psx %08x  %08x  %s" % (a, w, mips(w, a)))
    off = h - p["cbase"]
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(p["code"][off:off + (end - h)])
        f.flush()
        out = subprocess.run([OBJDUMP, "-D", "-b", "binary", "-m", "powerpc:common", "-EB",
                              "--adjust-vma=0x%x" % h, f.name], capture_output=True, text=True).stdout
    for ln in out.splitlines()[7:]:
        print("  " + ln)


if __name__ == "__main__":
    main()
