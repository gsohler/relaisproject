#!/usr/bin/env python3
"""run_sim.py - runs the bootloader's disk code (built with SDCC, same flags
as the bootloader) in the uCsim HCS08 simulator (package sdcc-ucsim) and
compares the results with the gcc build.

    python3 test/sim/run_sim.py build/relay_fw-<version>.s19

Checks:
  1. disk_read() of the volume sectors gives the same bytes as the gcc build
  2. writing the firmware file programs the same bytes as in the file and
     ends with status OK (CRC check passed, info block written)
"""
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
FLAGS = ["-ms08", "--std-sdcc11", "--opt-code-size", "--stack-auto", "-DXTAL_MHZ=12",
         "-I" + os.path.join(ROOT, "src"), "-I" + os.path.join(ROOT, "boot")]
MEM = ["--code-loc", "0xE800", "--data-loc", "0x00B0", "--xram-loc", "0x0100",
       "--xram-size", "0x0B00", "--stack-loc", "0xE7FF"]
APP_START, APP_INFO, BOOT_START = 0x1960, 0xDBB0, 0xDC00
UPD_OK = 2


def run(cmd, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, **kw)
    if r.returncode:
        sys.exit("run_sim: %s failed:\n%s%s" % (cmd[0], r.stdout, r.stderr))
    return r.stdout


def ihx(path, chunks):
    """chunks: list of (addr, bytes)"""
    with open(path, "w") as f:
        for addr, data in chunks:
            for i in range(0, len(data), 16):
                d = data[i:i + 16]
                a = addr + i
                rec = bytes([len(d), a >> 8, a & 0xFF, 0]) + d
                f.write(":%s%02X\n" % (rec.hex().upper(), (-sum(rec)) & 0xFF))
        f.write(":00000001FF\n")


def simulate(work, files, dumps):
    """runs until sim_done(), returns {addr: bytes} for the dump ranges"""
    m = re.search(r"([0-9A-F]{8})\s+_sim_done\b", open(os.path.join(work, "sim.map")).read())
    stop = int(m.group(1), 16)
    cmds = "reset\nbreak 0x%04x\nrun\n" % stop
    for a, n in dumps:
        cmds += "dump rom 0x%04x 0x%04x 16\n" % (a, a + n - 1)
    cmds += "quit\n"
    out = subprocess.run(["shc08", "-t", "HCS08"] + files, input=cmds, capture_output=True,
                         text=True, timeout=600).stdout
    if "Stop at 0x%06x" % stop not in out and "0x%04x" % stop not in out.lower():
        sys.exit("run_sim: simulation did not reach sim_done():\n" + out[-2000:])
    mem = {}
    for line in out.splitlines():
        m = re.match(r"^0x([0-9a-f]{4})\s+((?:[0-9a-f]{2} ?)+)", line.strip())
        if m:
            base = int(m.group(1), 16)
            for i, b in enumerate(m.group(2).split()):
                mem[base + i] = int(b, 16)
    return mem


# ---------------------------------------------------------------------------
# current measurement: SDCC build of src/current.c vs. a Python model
# ---------------------------------------------------------------------------
APP_FLAGS = ["-ms08", "--std-sdcc11", "--opt-code-size", "-DXTAL_MHZ=12", "-DSIM_TEST",
             "-I" + os.path.join(ROOT, "src")]
APP_MEM = ["--code-loc", "0xA000", "--data-loc", "0x00B0", "--xram-loc", "0x0100",
           "--xram-size", "0x0B00", "--stack-loc", "0xDFFF"]
COS = [127, 121, 103, 75, 39, 0, -39, -75, -103, -121, -127, -121, -103, -75, -39, 0, 39, 75, 103, 121]
SIN = [0, 39, 75, 103, 121, 127, 121, 103, 75, 39, 0, -39, -75, -103, -121, -127, -121, -103, -75, -39]


def isqrt(v):
    return int(math.isqrt(v))


def cdiv(a, b):
    """C integer division (truncates toward zero)"""
    q = abs(a) // abs(b)
    return q if (a >= 0) == (b > 0) else -q


def sim_zero(c):
    """zero points set by test/sim/sim_current.c"""
    return 2040 * 16 + c * 37 - 60


def model(samples, ua_per_lsb=12207, n=100):
    """exact integer model of evaluate() in src/current.c (zero points known)"""
    out = []
    for c in range(6):
        xs = [samples[k][c] for k in range(n)]
        mean = (sum(xs) + n // 2) // n
        mean16 = (sum(xs) * 16 + n // 2) // n
        dc16 = mean16 - sim_zero(c)
        dc = max(-32767, min(32767, cdiv(dc16 * ua_per_lsb, 16000)))
        sq = re = im = 0
        for k, x in enumerate(xs):
            d = x - mean
            sq += d * d
            re += d * COS[k % 20]
            im += d * SIN[k % 20]
        ac2 = (sq // n) << 8
        ac2 = min(0xFFFFFFFF, ac2 + dc16 * dc16)
        rms = min(65535, isqrt(ac2) * ua_per_lsb // 16000)
        re, im, shift = abs(re), abs(im), 0
        while re > 46000 or im > 46000:
            re >>= 1
            im >>= 1
            shift += 1
        mag = isqrt(re * re + im * im) << shift
        i50 = min(65535, ((mag >> 5) * 2032 // 35701) * ua_per_lsb // 16000)
        out.append((i50, rms, dc))
    return out


def current_test(work):
    import random
    random.seed(1)
    amps = [1.0, 5.0, 0.0, 10.0, 2.0, 14.0]
    dc_amps = [0.0, 0.0, 1.5, 0.0, -0.5, 0.0]
    lsb = 12207e-6
    samples = []
    for k in range(100):
        row = []
        for c in range(6):
            w = 2 * math.pi * 50 * k / 1000.0
            i = amps[c] * math.sqrt(2) * (math.sin(w + c) + (0.3 * math.sin(3 * w) if c == 1 else 0))
            i += dc_amps[c]
            row.append(max(0, min(4095, round(2040 + i / lsb + random.uniform(-3, 3)))))
        samples.append(row)
    objs = []
    for src in ["test/sim/sim_current.c", "src/current.c"]:
        obj = os.path.join(work, "c_" + os.path.basename(src).replace(".c", ".rel"))
        run(["sdcc"] + APP_FLAGS + APP_MEM + ["-c", os.path.join(ROOT, src), "-o", obj])
        objs.append(obj)
    ihx_path = os.path.join(work, "simc.ihx")
    run(["sdcc", "-ms08", "--out-fmt-ihx"] + APP_MEM + objs + ["-o", ihx_path])
    shutil.copy(ihx_path.replace(".ihx", ".map"), os.path.join(work, "sim.map"))
    p = os.path.join(work, "samples.ihx")
    ihx(p, [(0x6000, b"".join(v.to_bytes(2, "big") for row in samples for v in row))])
    mem = simulate(work, [ihx_path, p], [(0x0C00, 0x40)])
    want = model(samples)

    def s16(v):
        return v - 0x10000 if v & 0x8000 else v
    got = [((mem[0x0C00 + 4 * c] << 8 | mem[0x0C01 + 4 * c]),
            (mem[0x0C02 + 4 * c] << 8 | mem[0x0C03 + 4 * c]),
            s16(mem[0x0C30 + 2 * c] << 8 | mem[0x0C31 + 2 * c])) for c in range(6)]
    fails = 0
    if mem.get(0x0C20) != 1:
        fails += 1
        print("FAIL current: no valid result")
    for c in range(6):
        if got[c] != want[c]:
            fails += 1
            print("FAIL current ch %d: sim %s, Python model %s" % (c, got[c], want[c]))
        if abs(got[c][0] / 1000.0 - amps[c]) > amps[c] * 0.01 + 0.03:
            fails += 1
            print("FAIL current ch %d: %.3f A, want %.2f A" % (c, got[c][0] / 1000.0, amps[c]))
        want_dc = dc_amps[c] - (sim_zero(c) - 2040 * 16) / 16.0 * lsb   # zero point offset
        if abs(got[c][2] / 1000.0 - want_dc) > 0.03:
            fails += 1
            print("FAIL current ch %d: DC %.3f A, want %.3f A" % (c, got[c][2] / 1000.0, want_dc))
    print("current: 6 channels compared (50 Hz %s; DC %s)" % (
        ", ".join("%.2f" % (g[0] / 1000.0) for g in got), ", ".join("%+.2f" % (g[2] / 1000.0) for g in got)))
    return fails


# ---------------------------------------------------------------------------
# zero-cross timing: SDCC build of src/zc_plan.c vs. a Python model
# ---------------------------------------------------------------------------
def s16(v):
    v &= 0xFFFF
    return v - 0x10000 if v & 0x8000 else v


ATAN = [10240, 6045, 3194, 1621, 814, 407, 204, 102, 51, 25, 13, 6, 3]


def cmod(a, b):
    """C remainder (sign of the dividend)"""
    return a - cdiv(a, b) * b


def zc_model(d, t0, now_tick, delay, margin):
    """exact integer model of zc_plan() (C division semantics)"""
    re = im = 0
    prof = [0] * 10
    for k, v in enumerate(d):
        re += v * COS[k % 20]
        im += v * SIN[k % 20]
        prof[k % 10] += abs(v)
    x, y, ang = re, im, 0
    if x < 0:
        x, y, ang = -x, -y, 40960

    def sdiv2(v, i):
        return v >> i if v >= 0 else -((-v) >> i)
    for k in range(13):
        dx, dy = sdiv2(y, k), sdiv2(x, k)
        if y > 0:
            x, y, ang = x + dx, y - dy, ang + ATAN[k]
        else:
            x, y, ang = x - dx, y + dy, ang - ATAN[k]
    amp = min(65535, cdiv(x, 4183))
    if amp < 3:
        return None
    ang = cmod(ang + 20480, 81920)
    if ang < 0:
        ang += 81920
    p = cmod(cdiv(ang, 16), 2560)
    shape, gap = 1, 0
    thr = max(prof) // 4
    jz = cmod(cdiv(p + 128, 256), 10)
    if prof[jz] <= thr:
        l = 0
        while l < 9 and prof[(jz + 10 - l - 1) % 10] <= thr:
            l += 1
        r = 0
        while r < 9 - l and prof[(jz + r + 1) % 10] <= thr:
            r += 1
        if l + r + 1 >= 3:
            shape, gap, margin = 2, l + r + 1, 0
            p = cmod(jz * 256 + (r - l) * 128 + 2560, 2560)
    now = s16(now_tick - t0) * 256
    m = now + 768 + margin + delay - p
    m = 0 if m <= 0 else cdiv(m + 2559, 2560)
    z = p + m * 2560
    st = z - margin - delay
    return ((t0 + cdiv(st, 256)) & 0xFFFF, (cmod(st, 256) * 375) >> 2,
            (t0 + cdiv(z + 511, 256)) & 0xFFFF, z, amp, p, shape, gap)


def load_current(shape, amp, freq, phase, t):
    """test signal in ADC steps: 0 = sine, 1 = LED lamp (pulses, gaps)"""
    w = 2 * math.pi * freq * t / 1000.0 + phase
    if shape == 0:
        return amp * math.sin(w)
    ph = w % math.pi
    if ph < 0.25 * math.pi or ph > 0.75 * math.pi:
        return 0.0
    sg = 1 if (w % (2 * math.pi)) < math.pi else -1
    return sg * amp * 2 * (1 - (ph - 0.25 * math.pi) / (0.5 * math.pi))


def zc_test(work):
    import random
    rng = random.Random(7)
    cases = []
    for i in range(16):
        shape = 1 if i >= 10 else 0
        amp = [21, 21, 60, 400, 12][i % 5]             # ADC steps: 0.18 A lamp ... 3.5 A
        freq = [50.0, 49.8, 50.2][i % 3]
        phase = rng.uniform(0, 2 * math.pi)
        noise = [0, 2, 3][i % 3]
        t0 = [100, 65500, 30000][i % 3]                # 65500: tick wraps around
        d = [round(load_current(shape, amp, freq, phase, k) + rng.uniform(-noise, noise))
             for k in range(40)]
        now = (t0 + 40) & 0xFFFF
        delay = [1280, 1613, 0, 5120][i % 4]
        margin = [128, 0][i % 2]
        cases.append((d, t0, now, delay, margin, shape, amp, freq, phase))
    cases.append(([0] * 40, 500, 540, 1280, 128, 0, 0, 50, 0))     # no current
    blob = bytes([len(cases)])
    for d, t0, now, delay, margin, *_ in cases:
        blob += b"".join(v.to_bytes(2, "big") for v in (t0, now, delay, margin))
        blob += b"".join((v & 0xFFFF).to_bytes(2, "big") for v in d)
    objs = []
    for src in ["test/sim/sim_zc.c", "src/zc_plan.c"]:
        obj = os.path.join(work, "z_" + os.path.basename(src).replace(".c", ".rel"))
        run(["sdcc"] + APP_FLAGS + APP_MEM + ["-c", os.path.join(ROOT, src), "-o", obj])
        objs.append(obj)
    ihx_path = os.path.join(work, "simz.ihx")
    run(["sdcc", "-ms08", "--out-fmt-ihx"] + APP_MEM + objs + ["-o", ihx_path])
    shutil.copy(ihx_path.replace(".ihx", ".map"), os.path.join(work, "sim.map"))
    p = os.path.join(work, "zc.ihx")
    ihx(p, [(0x6000, blob)])
    mem = simulate(work, [ihx_path, p], [(0x0C00, 20 * len(cases))])
    fails, worst, gaps_ok, gaps = 0, 0.0, 0, 0
    for i, (d, t0, now, delay, margin, shape, amp, freq, phase) in enumerate(cases):
        o = [mem.get(0x0C00 + 20 * i + k, 0) & 0xFF for k in range(20)]
        w16 = lambda k: o[k] << 8 | o[k + 1]
        z = (w16(7) << 16) | w16(9)
        z = z - (1 << 32) if z & 0x80000000 else z
        got = None if not o[0] else (w16(1), w16(3), w16(5), z, w16(11), w16(13), o[15], o[16])
        want = zc_model(d, t0, now, delay, margin)
        if got != want:
            fails += 1
            print("FAIL zc case %d: sim %s, Python model %s" % (i, got, want))
            continue
        if want is None:
            if amp:
                fails += 1
                print("FAIL zc case %d: no plan for a valid signal" % i)
            continue
        zt = want[3] / 256.0                            # target, ms after sample 0
        lead = want[3] - (0 if want[6] == 2 else margin) - delay - s16(now - t0) * 256
        if lead < 768:
            fails += 1
            print("FAIL zc case %d: pulse lead %d" % (i, lead))
        if shape == 0:
            w = 2 * math.pi * freq / 1000.0
            k = round((w * zt + phase) / math.pi)
            err = abs(zt - (k * math.pi - phase) / w)
            worst = max(worst, err)
            if err > 0.35 or want[6] != 1:
                fails += 1
                print("FAIL zc case %d: sine zero off by %.3f ms, shape %d" % (i, err, want[6]))
        else:
            gaps += 1
            quiet = all(load_current(1, amp, freq, phase, zt + u) == 0 for u in (-1.0, 0.0, 1.0))
            if want[6] == 2 and quiet:
                gaps_ok += 1
            else:
                fails += 1
                print("FAIL zc case %d: LED target %.2f ms not in a gap (shape %d)" % (i, zt, want[6]))
    print("zc: %d cases compared, sine zero within %.3f ms, LED target +-1 ms current-free %d/%d"
          % (len(cases), worst, gaps_ok, gaps))
    return fails


def firmware_end(text):
    end = 0
    for line in text.decode().splitlines():
        if line.startswith("S1"):
            raw = bytes.fromhex(line[2:])
            a = raw[1] << 8 | raw[2]
            if a < APP_INFO:
                end = max(end, a + len(raw) - 4)
    return end


def reduced_firmware(fw_path, work):
    raw_path = os.path.join(os.path.dirname(fw_path), "relay_cdc.s19")
    keep = []
    for line in open(raw_path):
        if line.startswith("S1"):
            raw = bytes.fromhex(line.strip()[2:])
            a = raw[1] << 8 | raw[2]
            if not (a < 0x4000 or a >= 0xFFC0):
                continue
        keep.append(line)
    small_raw = os.path.join(work, "small_raw.s19")
    small_fw = os.path.join(work, "small_fw.s19")
    open(small_raw, "w").write("".join(keep))
    run([sys.executable, os.path.join(ROOT, "tools", "mkfw.py"), small_raw,
         "--version", "simtest", "-o", small_fw])
    return open(small_fw, "rb").read()


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    if not shutil.which("shc08"):
        sys.exit("run_sim: shc08 not found (sudo apt install sdcc-ucsim)")
    fw_path = os.path.abspath(sys.argv[1])
    work = tempfile.mkdtemp(prefix="relay_sim_")
    objs = []
    for src in ["test/sim/sim_main.c", "boot/disk.c", "boot/util.c", "test/sim/flash_sim.c"]:
        obj = os.path.join(work, os.path.basename(src).replace(".c", ".rel"))
        run(["sdcc"] + FLAGS + MEM + ["-c", os.path.join(ROOT, src), "-o", obj])
        objs.append(obj)
    run(["sdcc", "-ms08", "--out-fmt-ihx"] + MEM + objs + ["-o", os.path.join(work, "sim.ihx")])
    run(["gcc", "-DHOST_TEST", "-I" + os.path.join(ROOT, "src"), "-I" + os.path.join(ROOT, "boot"),
         "-o", os.path.join(work, "host_image"), os.path.join(HERE, "host_image.c"),
         os.path.join(ROOT, "boot/disk.c"), os.path.join(ROOT, "boot/util.c"),
         os.path.join(ROOT, "src/flash.c")], cwd=work)
    image = subprocess.run([os.path.join(work, "host_image")], capture_output=True).stdout

    fails = 0
    # 1. read the volume sectors
    for lba in (0, 1, 2, 7, 13, 14, 15, 16, 2047):
        p = os.path.join(work, "params.ihx")
        ihx(p, [(0x0C00, bytes([lba >> 8, lba & 0xFF, 0, 0, 0]))])
        mem = simulate(work, [os.path.join(work, "sim.ihx"), p], [(0x0C10, 512)])
        got = bytes(mem.get(0x0C10 + i, -1) & 0xFF for i in range(512))
        want = image[lba * 512:(lba + 1) * 512]
        if got != want:
            fails += 1
            diff = [i for i in range(512) if got[i] != want[i]]
            print("FAIL sector %d: %d bytes differ, first at %d: sim %02X gcc %02X"
                  % (lba, len(diff), diff[0], got[diff[0]], want[diff[0]]))
    print("read: %d sectors compared" % 9)

    # 2. write the firmware file
    text = open(fw_path, "rb").read()
    if len(text) > 0x7000 - 64 or firmware_end(text) > 0x6000:
        # The harness keeps the file text at 0x6000-0xCFFF, so the firmware
        # must end below 0x6000: test with the first part of the application
        # (records up to 0x4000 plus the vectors), packed by tools/mkfw.py.
        text = reduced_firmware(fw_path, work)
        print("write: firmware larger than the harness, using its part 0x%04X-0x3FFF" % APP_START)
    p = os.path.join(work, "params.ihx")
    ihx(p, [(0x0C00, bytes([0, 0, 0xEE, 0, 1])), (0x6000, text + bytes(64))])
    expect = {}
    for line in text.decode().splitlines():
        if line.startswith("S1"):
            raw = bytes.fromhex(line[2:])
            for i, b in enumerate(raw[3:-1]):
                expect[(raw[1] << 8 | raw[2]) + i] = b
    code_end = max(a for a in expect if a < APP_INFO) + 1
    mem = simulate(work, [os.path.join(work, "sim.ihx"), p],
                   [(0x0C02, 1), (APP_START, code_end - APP_START), (APP_INFO, BOOT_START - APP_INFO)])
    if mem.get(0x0C02) != UPD_OK:
        fails += 1
        print("FAIL write: status %s, want %d (OK)" % (mem.get(0x0C02), UPD_OK))
    bad = [a for a in list(range(APP_START, code_end)) + list(range(APP_INFO, BOOT_START))
           if mem.get(a) != expect.get(a, 0xFF)]
    if bad:
        fails += 1
        print("FAIL write: %d flash bytes differ, first 0x%04X: sim %s want %02X"
              % (len(bad), bad[0], mem.get(bad[0]), expect.get(bad[0], 0xFF)))
    print("write: %d bytes compared, status %s" % (len(expect), mem.get(0x0C02)))
    fails += current_test(work)
    fails += zc_test(work)
    shutil.rmtree(work)
    print("simulator: %s" % ("all tests passed" if not fails else "%d FAILURES" % fails))
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
