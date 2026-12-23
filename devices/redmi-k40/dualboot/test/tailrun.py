#!/usr/bin/env python3
"""
The tail's own bytes, run in Unicorn (the qemu CPU, in this process: no host mmap at the phone's addresses, so it
works on WSL 1 too): a kernel slot as mkdualboot made it (check.py --slot), at a 2 MiB-aligned base + 0x80000 as
ABL puts it, entered at its first byte at EL1 with the MMU off, x0 = an FDT, x1..x3 = 0.

  tailrun.py SLOT.bin [--base HEX] [--count] FILE.dtb:ios|android [FILE.dtb:ios|android ...]

(--count: how many of the tail's instructions ran and how many FDT reads it made -- its cost on each boot)

Nothing is patched: `ic iallu` and the system-register reads run as they are. Stops where the tail goes next --
code1's target (Linux's stext) or the FD's base -- and checks:
  every load and store of the tail's own (its code and parameters, its stack, the FDT, the handoff record) is
    naturally aligned (Device memory with the MMU off), and it writes nowhere in the Image or what follows it but
    its stack;
  android: x0 = the FDT, x1..x3 = 0, sp = ABL's, nothing written to the FD's or the payload's window;
  ios:     x0 = the FDT, x1..x3 = 0, the FD's window = the slot's FD, the payload window = the slot's XNUP but for
           the handoff record, and the record: what the FDT said, EL1, where things were.
Exit 1 on any failure.
"""
import struct, sys
from unicorn import (Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE,
                     UC_MEM_WRITE)
from unicorn.arm64_const import (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                 UC_ARM64_REG_X30, UC_ARM64_REG_SP, UC_ARM64_REG_PC, UC_ARM64_REG_PSTATE)

FDT_AT, ABL_STACK = 0xAF000000, 0xBF000000
PATTERN = 0xA5


def up(n, a=0x1000):
    return (n + a - 1) // a * a


def btarget(ins, at):
    if ins & 0xFC000000 != 0x14000000:
        return None
    imm = ins & 0x3FFFFFF
    return at + (imm - (1 << 26) if imm & 0x2000000 else imm) * 4


def run_case(slot, base, dtb_path, want):
    image_size = struct.unpack_from('<Q', slot, 16)[0]
    pb = [o for o in range(0x40, 0x1000, 8) if slot[o:o + 8] == b'HKDTAIL1']
    if len(pb) != 1:
        return 'not one parameter block'
    (_, rules, fd_off, fd_size, fd_base, xnup_off, xnup_size, payload_base, handoff_off, stack_off,
     _) = struct.unpack_from('<II9Q', slot, pb[0] + 8)
    code0, code1 = struct.unpack_from('<II', slot, 0)
    stext = btarget(code1, 4)
    if code0 != 0x14000010 or stext is None:
        return 'code0/code1'
    fdt = open(dtb_path, 'rb').read()

    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(base, up(image_size, 0x10000))
    uc.mem_write(base, slot)
    uc.mem_map(fd_base, up(fd_size))
    uc.mem_write(fd_base, bytes([PATTERN]) * fd_size)
    uc.mem_map(payload_base, 0x4000000)
    uc.mem_write(payload_base, bytes([PATTERN]) * xnup_size)
    uc.mem_map(FDT_AT, 0x800000)
    uc.mem_write(FDT_AT, fdt)
    uc.mem_map(ABL_STACK, 0x10000)
    abl_sp = ABL_STACK + 0x10000 - 0x100
    stack_lo, stack_hi = base + stack_off - 0x10000, base + stack_off
    problems = []

    cost = {'fdt': 0, 'insns': 0}

    def watch(uc, access, addr, size, value, what):
        if what == 'fdt':
            cost['fdt'] += 1
        if addr % min(size, 8):
            problems.append(f'unaligned {size}-byte access at {addr:#x} ({what})')
        if access == UC_MEM_WRITE and what == 'image' and not stack_lo <= addr < stack_hi:
            problems.append(f'a write into the Image at {addr - base:#x}')
    rw = UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE
    # writes anywhere in the slot's room (only the stack may take them); reads of the tail's own and its stack (the
    # copies' sources are checked 16-aligned by the tail itself, and hooking 3 MiB of reads would be slow)
    uc.hook_add(UC_HOOK_MEM_WRITE, watch, 'image', base, base + up(image_size, 0x10000) - 1)
    uc.hook_add(UC_HOOK_MEM_READ, watch, 'tail', base, base + 0xFFF)
    uc.hook_add(UC_HOOK_MEM_READ, watch, 'stack', stack_lo, stack_hi - 1)
    uc.hook_add(rw, watch, 'fdt', FDT_AT, FDT_AT + 0x800000 - 1)
    uc.hook_add(rw, watch, 'handoff', payload_base + handoff_off, payload_base + handoff_off + 127)
    stop = {}

    def arrive(uc, addr, size, where):
        stop['where'] = where
        stop['regs'] = [uc.reg_read(r) for r in (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3,
                                                  UC_ARM64_REG_SP)]
        uc.emu_stop()
    uc.hook_add(UC_HOOK_CODE, arrive, 'android', base + stext, base + stext)
    uc.hook_add(UC_HOOK_CODE, arrive, 'ios', fd_base, fd_base)
    if COUNT:
        def tick(uc, addr, size, ud):
            cost['insns'] += 1
        uc.hook_add(UC_HOOK_CODE, tick, None, base, base + 0xFFF)

    uc.reg_write(UC_ARM64_REG_PSTATE, 0x3C5)                                 # EL1h, DAIF masked
    for r in (UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3, UC_ARM64_REG_X30):
        uc.reg_write(r, 0)
    uc.reg_write(UC_ARM64_REG_X0, FDT_AT)
    uc.reg_write(UC_ARM64_REG_SP, abl_sp)
    try:
        uc.emu_start(base, 0, timeout=20 * 1000 * 1000, count=50 * 1000 * 1000)
    except UcError as e:
        return f'stopped by {e} at pc {uc.reg_read(UC_ARM64_REG_PC):#x}'
    if 'where' not in stop:
        return f'went nowhere (pc {uc.reg_read(UC_ARM64_REG_PC):#x})'
    if problems:
        return '; '.join(sorted(set(problems))[:4])
    x0, x1, x2, x3, sp = stop['regs']
    if x0 != FDT_AT or x1 or x2 or x3:
        return f'{stop["where"]}: x0..x3 = {x0:#x} {x1:#x} {x2:#x} {x3:#x}'
    fdw = bytes(uc.mem_read(fd_base, fd_size))
    pw = bytes(uc.mem_read(payload_base, xnup_size))
    if stop['where'] == 'android':
        if sp != abl_sp:
            return 'android: sp is not ABL\'s'
        if fdw != bytes([PATTERN]) * fd_size or pw != bytes([PATTERN]) * xnup_size:
            return 'android: the FD or payload window was written'
        said = 'android: x0 = FDT, x1..x3 = 0, sp = ABL\'s, windows untouched'
    else:
        x = slot[xnup_off:xnup_off + xnup_size]
        if fdw != slot[fd_off:fd_off + fd_size]:
            return 'ios: the FD window is not the slot\'s FD'
        if pw[:handoff_off] != x[:handoff_off] or pw[handoff_off + 128:] != x[handoff_off + 128:]:
            return 'ios: the payload window is not the slot\'s XNUP'
        h = pw[handoff_off:handoff_off + 128]
        (mg, ver, verdict, why, pu, hrules, fsize, dtb, ibase, hsp, el, sctlr) = struct.unpack_from('<8s6I5Q', h)
        suffix = h[72:80].split(b'\0')[0].decode()
        if mg != b'HKDHAND1' or ver != 1 or verdict != 1 or dtb != FDT_AT or ibase != base or hsp != abl_sp \
                or hrules != rules or el != 4:
            return f'ios: handoff record {mg} v{ver} verdict {verdict} dtb {dtb:#x} base {ibase:#x} EL {el >> 2}'
        said = (f'ios: x0 = FDT, x1..x3 = 0, FD {fd_size:#x} -> {fd_base:#x}, XNUP {xnup_size:#x} -> {payload_base:#x}, '
                f'handoff why {why:#x} pureason {pu:#x} suffix {suffix or "-"} EL1')
    if COUNT:
        said += f' [{cost["insns"]} instructions of the tail, {cost["fdt"]} FDT reads]'
    if stop['where'] != want:
        return f'{said} -- expected {want}'
    return 'ok ' + said


COUNT = False


def watch_works():
    """the alignment watch is not vacuous: an unaligned `ldr w0, [x1]` into a watched range is seen, size and all"""
    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.mem_map(0x10000, 0x1000)
    uc.mem_map(FDT_AT, 0x1000)
    uc.mem_write(0x10000, struct.pack('<II', 0xB9400020, 0xD503201F))       # ldr w0, [x1]; nop
    uc.reg_write(UC_ARM64_REG_X1, FDT_AT + 2)
    seen = []
    uc.hook_add(UC_HOOK_MEM_READ, lambda uc, acc, addr, size, value, ud: seen.append((addr, size)), None,
                FDT_AT, FDT_AT + 0xFFF)
    uc.emu_start(0x10000, 0x10004)
    return seen == [(FDT_AT + 2, 4)]


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    if not watch_works():
        sys.exit('FAIL: the memory watch does not see an unaligned load: the alignment check would prove nothing')
    global COUNT
    slot = open(args.pop(0), 'rb').read()
    base = 0xA8080000
    while args and args[0].startswith('--'):
        if args[0] == '--base':
            base = int(args[1], 16)
            args = args[2:]
        elif args[0] == '--count':
            COUNT = True
            args = args[1:]
        else:
            sys.exit(f'tailrun: unknown option {args[0]}')
    failed = 0
    for case in args:
        path, want = case.rsplit(':', 1)
        r = run_case(slot, base, path, want)
        name = path.rsplit('/', 1)[-1]
        if r.startswith('ok '):
            print(f'  {name}: {r[3:]}')
        else:
            failed += 1
            print(f'FAIL {name} ({want}) at {base:#x}: {r}')
    sys.exit(1 if failed else 0)


if __name__ == '__main__':
    main()
