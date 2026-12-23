# Emits our own "blend" kernel (k31): the last pass of every generated frame. It turns the U-Net's 16 int8 channels
# into five blend weights, mixes the reconstructed images with them, composites the game's UI over the result and
# writes the finished pixel into the (redirected) output of the generated frame. It replaces the translated module
# in a pack as it is: same kernel interface (p_desc, 48-byte slots, the constant buffer by value in p_cb0), 8 x 8
# threads per block, one thread per output pixel.
#
# Usage: python gen_blend_ptx.py <out.ptx> [--hdr] [--premul 0|1]
#   --hdr      the HDR10 pack: the reconstructed images are four textures (slots 1..4) and the output is R10G10B10A2.
#              Default (SDR): three textures (slots 1..3) whose alpha channels carry a fourth image, output R8G8B8A8.
#   --premul   1 (default): the UI texture (slot 9) is premultiplied, 0: its colour is multiplied by its alpha here.
#
# Slots: 0 = the U-Net output (16 int8 per texel, half resolution, read as 16 raw bytes), 5 = weights (raw buffer,
# 16 bytes per row, 5 rows for each of the 4 sub-pixel positions), 6 / 7 = scale / bias (raw buffers, one float per
# position and channel, rows of 16 bytes), 1..4 = reconstructed images, 8 = the HUD-less colour (the reference the
# modes 4 and 5 distance masks compare against slot 10), 9 = UI with alpha, 10 = the back buffer, 11 / 12 = the two
# frames of the motion-free blend (all textures read through the texture object at +40 of the slot), 32 = the
# output (base address +0, size +16 w, +20 h, +24 d, texel size +28, pitch +36). The slot labels follow Intel's
# tables (libxess-weights tools/XEFG_SETTINGS.md "UI composition": t8 = HUD-less colour, t9 = UI texture,
# t10 = back buffer); an earlier revision of this header mislabelled 8 "previous frame" and 10 "UI colour".
#
# Constant buffer (5 registers, 18 dwords): r0.xy = origin of slot 10, r0.zw = origin of slot 9, r1.xy = origin of
# slot 8, r1.zw = origin of slots 11 and 12 (each added to the thread's pixel), r2.xy = origin of the output pixel,
# r2.zw = extent of the picture (for the debug frame), r3.xy = number of pixels to do (a thread at or past it does
# nothing), r3.z = UI mode (2..5, anything else = no UI), r3.w = debug frame on/off, r4.x = frame counter.
#
# What it computes, per pixel (x, y) (every float operation below in the order and rounding written, ftz):
#   w_k      = sigmoid(fma(scale_k, float(dot_k), bias_k)), k = 0..4. dot_k = the 16 int8 channels of the half-
#              resolution texel (x/2, y/2) (zero outside slot 0) dotted with row (sub + 4k) of the weights, where
#              sub = (x & 1) | ((y << 1) & 2); a row, scale or bias that does not fit its buffer reads as 0.
#              sigmoid(v) = 1 / (1 + ex2(-1.4427 v)) with the fast ex2 and the fast reciprocal.
#   SDR:  A = fma(t1 - t2, w2, t2)                       (rgb of images 1, 2)
#         N = (t1.a, t2.a, t3.a)                          (the fourth image)
#         C = fma(fma(t3.rgb - N, w0, N - A), w1, A)
#   HDR:  A = fma(t3 - t4, w0, t4); B = fma(t1 - t2, w2, t2); C = fma(A - B, w1, B)
#   both: F = fma(s11 - s12, w3, s12); colour = fma(C - F, w4, F)
#   UI modes (r3.z): 2 smoothstep(10 * alpha of slot 9) mix towards slot 10; 3 UI over the colour (slot 9);
#   4 a mask from the distance between slots 8 and 10 mixes the colour with slot 10 (fma(k, colour - s8, s10));
#   5 modes 3 and 4 combined. The debug frame (r3.w != 0) paints a magenta border and a marker bar.
#   Output: each channel saturated, scaled by 4096 (HDR 16384), floored, converted to unorm exactly as the D3D
#   store does it (v * 255 + 2047) >> 12 (HDR (v * 1023 + 8191) >> 14), alpha 1.
import argparse

ap = argparse.ArgumentParser()
ap.add_argument("out")
ap.add_argument("--hdr", action="store_true")
ap.add_argument("--premul", type=int, default=1, choices=(0, 1))
a = ap.parse_args()
HDR, PREMUL = a.hdr, a.premul == 1

L = []
NREG = [0]
NQ = [0]


def w(s=""):
    L.append(s)


def r():
    """A fresh 32-bit register."""
    NREG[0] += 1
    return f"%r{NREG[0]}"


def rs(n):
    return [r() for _ in range(n)]


def ptx(op, *args):
    w(f"    {op} {', '.join(str(g) for g in args)};")


def handle(slot):
    """A fresh 64-bit register holding the texture object of a slot (own register for every use: the D3D12 rewrite
    finds the sampler of a fetch through it)."""
    NQ[0] += 1
    q = f"%q{NQ[0]}"
    ptx("ld.param.u64", q, f"[p_s{slot}+40]")
    return q


def fetch(slot, x, y):
    """Integer-coordinate fetch of the texel (x, y) of a texture slot -> 4 registers."""
    d = rs(4)
    q = handle(slot)
    w(f"    tex.2d.v4.f32.s32 {{{', '.join(d)}}}, [{q}, {{{x}, {y}}}];")
    return d


def fma(d, x, y, z):
    ptx("fma.rn.ftz.f32", d, x, y, z)


def sub(d, x, y):
    ptx("sub.rn.ftz.f32", d, x, y)


def mul(d, x, y):
    ptx("mul.rn.ftz.f32", d, x, y)


ONE, TWO, THREE = "0f3F800000", "0f40000000", "0f40400000"

# ---- kernel header -----------------------------------------------------------------------------------------
slots = [0, 1, 2, 3] + ([4] if HDR else []) + [5, 6, 7, 8, 9, 10, 11, 12, 32]
w("// GENERATED by tools/kernels/gen_blend_ptx.py - do not edit by hand.")
w(f"// numthreads 8 x 8 x 1; ftz; {'HDR10' if HDR else 'SDR'}; UI {'premultiplied' if PREMUL else 'straight alpha'}")
w(".version 7.0")
w(".target sm_75")
w(".address_size 64")
w("")
w(".visible .entry dxil_main(")
w("    .param .u64 p_desc,")
for s in slots:
    w(f"    .param .align 16 .b8 p_s{s}[48],")
w("    .param .align 16 .b8 p_cb0[80]")
w(") .reqntid 8, 8, 1")
w("{")
body_at = len(L)          # register declarations are inserted here once the body is known

# ---- thread, bounds, coordinates ---------------------------------------------------------------------------
x, y, t0, t1 = rs(4)
w("    mov.u32 %s, %%ctaid.x;" % t0)
w("    mov.u32 %s, %%ntid.x;" % t1)
w("    mov.u32 %s, %%tid.x;" % x)
ptx("mad.lo.s32", x, t0, t1, x)
w("    mov.u32 %s, %%ctaid.y;" % t0)
w("    mov.u32 %s, %%ntid.y;" % t1)
w("    mov.u32 %s, %%tid.y;" % y)
ptx("mad.lo.s32", y, t0, t1, y)
ext = rs(4)
ptx("ld.param.v4.b32", "{" + ", ".join(ext) + "}", "[p_cb0+48]")
w("    setp.hs.u32 %%pa, %s, %s;" % (x, ext[0]))
w("    setp.hs.or.u32 %%pa, %s, %s, %%pa;" % (y, ext[1]))
w("    @%pa bra DONE;")

c0, c1, c2 = rs(4), rs(4), rs(4)
ptx("ld.param.v4.b32", "{" + ", ".join(c0) + "}", "[p_cb0+0]")
ptx("ld.param.v4.b32", "{" + ", ".join(c1) + "}", "[p_cb0+16]")
ptx("ld.param.v4.b32", "{" + ", ".join(c2) + "}", "[p_cb0+32]")
x10, y10, x9, y9, x8, y8, x11, y11 = rs(8)
ptx("add.s32", x10, c0[0], x)
ptx("add.s32", y10, c0[1], y)
ptx("add.s32", x9, c0[2], x)
ptx("add.s32", y9, c0[3], y)
ptx("add.s32", x8, c1[0], x)
ptx("add.s32", y8, c1[1], y)
ptx("add.s32", x11, c1[2], x)
ptx("add.s32", y11, c1[3], y)
hx, hy = rs(2)
ptx("shr.u32", hx, x, 1)
ptx("shr.u32", hy, y, 1)

# ---- the 16 int8 channels of the half-resolution texel (zero when outside slot 0) ---------------------------
base0, wd, ht, dp, esz, pitch = r(), r(), r(), r(), r(), r()
ptx("ld.param.u64", "%b0", "[p_s0+0]")
ptx("ld.param.u32", wd, "[p_s0+16]")
ptx("ld.param.u32", ht, "[p_s0+20]")
ptx("ld.param.u32", dp, "[p_s0+24]")
ptx("ld.param.u32", esz, "[p_s0+28]")
ptx("ld.param.u32", pitch, "[p_s0+36]")
ptx("setp.lt.u32", "%pn", hx, wd)
ptx("setp.lt.and.u32", "%pn", hy, ht, "%pn")
ptx("setp.lt.and.u32", "%pn", "0", dp, "%pn")
off0 = r()
ptx("mul.lo.s32", off0, hx, esz)
tmp = r()
ptx("mad.lo.s32", tmp, hy, pitch, off0)
ptx("cvt.u64.u32", "%a0", tmp)
ptx("add.s64", "%a0", "%b0", "%a0")
u = rs(4)
for v in u:
    ptx("mov.b32", v, "0")
w("    @%%pn ld.global.nc.v4.b32 {%s}, [%%a0];" % ", ".join(u))

# ---- sub-pixel position and the five weight rows ------------------------------------------------------------
sub_ = r()
t_ = r()
ptx("and.b32", sub_, x, "1")
ptx("shl.b32", t_, y, "1")
ptx("and.b32", t_, t_, "2")
ptx("or.b32", sub_, t_, sub_)
ptx("ld.param.u64", "%wb", "[p_s5+0]")
wsz = r()
ptx("ld.param.u32", wsz, "[p_s5+32]")
ptx("ld.param.u64", "%sb", "[p_s6+0]")
ssz = r()
ptx("ld.param.u32", ssz, "[p_s6+32]")
ptx("ld.param.u64", "%bb", "[p_s7+0]")
bsz = r()
ptx("ld.param.u32", bsz, "[p_s7+32]")
sub4 = r()
ptx("shl.b32", sub4, sub_, "2")

img = {}


def fetch_images():
    """The motion-free pair, then the reconstructed images. Issued after the weights: with the reads first the
    kernel needs 81 registers instead of 54 and runs a quarter slower in the D3D12 pack."""
    global f11, f12
    f11 = fetch(11, x11, y11)
    f12 = fetch(12, x11, y11)
    if HDR:
        for s in (3, 4, 1, 2):
            img[s] = fetch(s, x, y)
    else:
        for s in (1, 2, 3):
            img[s] = fetch(s, x, y)


def weight_row(k, dst):
    """dst = the four words of row (sub + 4k) of the weights buffer, 0 when the row does not fit."""
    ro = r()
    ptx("or.b32", ro, sub_, str(4 * k))
    off = r()
    ptx("shl.b32", off, ro, "4")
    end = r()
    ptx("add.s32", end, off, "16")
    ptx("setp.le.u32", "%pw", end, wsz)
    for v in dst:
        ptx("mov.b32", v, "0")
    w("    cvt.u64.u32 %%wa, %s;" % off)
    ptx("add.s64", "%wa", "%wb", "%wa")
    w("    @%%pw ld.global.nc.v4.u32 {%s}, [%%wa];" % ", ".join(dst))


def scalar(base, size, k, dst):
    """dst = the float at (rows of 16 bytes) k * 16 + 4 * sub of a raw buffer, 0 when that is not inside it."""
    off = r()
    ptx("add.s32", off, sub4, str(16 * k))
    end = r()
    ptx("add.s32", end, off, "4")
    ptx("setp.le.u32", "%ps", end, size)
    ptx("mov.b32", dst, "0")
    w("    cvt.u64.u32 %%wa, %s;" % off)
    ptx("add.s64", "%wa", base, "%wa")
    w("    @%%ps ld.global.nc.u32 %s, [%%wa];" % dst)


# ---- the five weights, one channel after the other (few registers live at a time) ---------------------------
weights = []
for k in range(5):
    row = rs(4)
    weight_row(k, row)
    scale, bias = r(), r()
    scalar("%sb", ssz, k, scale)
    scalar("%bb", bsz, k, bias)
    # dp4a chain over the four words, first word first, accumulating from 0
    cur = "0"
    for j in range(4):
        nxt = r()
        ptx("dp4a.s32.s32", nxt, u[j], row[j], cur)
        cur = nxt
    f = r()
    ptx("cvt.rn.f32.s32", f, cur)
    v = r()
    fma(v, scale, f, bias)
    e = r()
    mul(e, v, "0fBFB8AA3B")
    ex = r()
    ptx("ex2.approx.ftz.f32", ex, e)
    den = r()
    ptx("add.rn.ftz.f32", den, ex, ONE)
    sg = r()
    ptx("div.approx.ftz.f32", sg, ONE, den)
    weights.append(sg)
w0, w1, w2, w3, w4 = weights
fetch_images()


def lerp3(dst, p, q, wt):
    """dst[c] = fma(p[c] - q[c], wt, q[c]) for c = 0..2"""
    for c in range(3):
        d = r()
        sub(d, p[c], q[c])
        fma(dst[c], d, wt, q[c])


# ---- reconstruction mix -----------------------------------------------------------------------------------
C = rs(3)
if HDR:
    A, B = rs(3), rs(3)
    lerp3(A, img[3], img[4], w0)
    lerp3(B, img[1], img[2], w2)
    lerp3(C, A, B, w1)
else:
    t1_, t2_, t3_ = img[1], img[2], img[3]
    # image 4's colour is carried in the alpha channels of the three textures
    alpha = [t1_[3], t2_[3], t3_[3]]
    D1 = rs(3)
    for c, (p, q) in enumerate(((t3_[0], t1_[3]), (t3_[1], t2_[3]), (t3_[2], t3_[3]))):
        sub(D1[c], p, q)
    A = rs(3)
    lerp3(A, t1_, t2_, w2)
    R = rs(3)
    for c in range(3):
        sub(R[c], alpha[c], A[c])
    P = rs(3)
    for c in range(3):
        fma(P[c], D1[c], w0, R[c])
    for c in range(3):
        fma(C[c], P[c], w1, A[c])
F = rs(3)
lerp3(F, f11, f12, w3)
col = rs(3)
for c in range(3):
    d = r()
    sub(d, C[c], F[c])
    fma(col[c], d, w4, F[c])

# ---- UI composition ----------------------------------------------------------------------------------------
out = rs(3)
for c in range(3):
    ptx("mov.b32", out[c], col[c])


def smooth_mask(v, scale):
    """s = saturate(v * scale); returns (s, s*s, fma(-s, 2, 3))"""
    m = r()
    mul(m, v, scale)
    s = r()
    ptx("cvt.ftz.sat.f32.f32", s, m)
    sq = r()
    mul(sq, s, s)
    ns = r()
    ptx("neg.ftz.f32", ns, s)
    t = r()
    fma(t, ns, TWO, THREE)
    return s, sq, t


def ui_over(dst, ui, base_col, alpha):
    """dst = base_col * (1 - alpha) + (ui rgb [* alpha when straight])"""
    o = r()
    sub(o, ONE, alpha)
    addend = ui
    if not PREMUL:
        addend = rs(3)
        for c in range(3):
            mul(addend[c], ui[c], alpha)
    for c in range(3):
        fma(dst[c], o, base_col[c], addend[c])
    return o, addend


def dist_mask(p, q):
    """k = 1 - smoothstep(20 * |p - q|)"""
    d = rs(3)
    for c in range(3):
        sub(d[c], p[c], q[c])
    sq1 = r()
    mul(sq1, d[1], d[1])
    s01 = r()
    fma(s01, d[0], d[0], sq1)
    s012 = r()
    fma(s012, d[2], d[2], s01)
    ln = r()
    ptx("sqrt.approx.ftz.f32", ln, s012)
    s, sq, t = smooth_mask(ln, "0f41A00000")
    nsq = r()
    ptx("neg.ftz.f32", nsq, sq)
    k = r()
    fma(k, nsq, t, ONE)
    return k


MODE = ext[2]
DBG = ext[3]
w("    setp.eq.s32 %pm, " + MODE + ", 2;")
w("    @%pm bra MODE2;")
w("    setp.eq.s32 %pm, " + MODE + ", 3;")
w("    @%pm bra MODE3;")
w("    setp.eq.s32 %pm, " + MODE + ", 4;")
w("    @%pm bra MODE4;")
w("    setp.eq.s32 %pm, " + MODE + ", 5;")
w("    @%pm bra MODE5;")
w("    bra OVERLAY;")

w("MODE2:")
ui10 = fetch(10, x10, y10)
ui9 = fetch(9, x9, y9)
m = r()
mul(m, ui9[3], "0f41200000")
s2 = r()
ptx("cvt.ftz.sat.f32.f32", s2, m)
sq2, ns2, t2 = r(), r(), r()
mul(sq2, s2, s2)
ptx("neg.ftz.f32", ns2, s2)
fma(t2, ns2, TWO, THREE)
sm = r()
mul(sm, sq2, t2)
for c in range(3):
    d = r()
    sub(d, ui10[c], col[c])
    fma(out[c], sm, d, col[c])
w("    bra OVERLAY;")

w("MODE3:")
ui9b = fetch(9, x9, y9)
ui_over(out, ui9b, col, ui9b[3])
w("    bra OVERLAY;")

w("MODE4:")
p8 = fetch(8, x8, y8)
p10 = fetch(10, x10, y10)
k4 = dist_mask(p8, p10)
for c in range(3):
    g = r()
    sub(g, col[c], p8[c])
    fma(out[c], k4, g, p10[c])
w("    bra OVERLAY;")

w("MODE5:")
p8b = fetch(8, x8, y8)
p10b = fetch(10, x10, y10)
p9b = fetch(9, x9, y9)
U = rs(3)
o5, add5 = ui_over(U, p9b, p8b, p9b[3])
# the mask compares the UI-over-the-HUD-less-colour (slot 8) colour U with slot 10
k5 = dist_mask(U, p10b)
nk = r()
ptx("neg.ftz.f32", nk, k5)
base = rs(3)
for c in range(3):
    fma(base[c], nk, U[c], p10b[c])
V = rs(3)
for c in range(3):
    fma(V[c], o5, col[c], add5[c])
for c in range(3):
    fma(out[c], k5, V[c], base[c])
w("OVERLAY:")

# ---- debug frame -----------------------------------------------------------------------------------------
# magenta where a pixel lies in the 64-pixel border strips of the picture or in the marker bar (frame counter).
w("    setp.eq.s32 %pd, " + DBG + ", 0;")
w("    @%pd bra STORE;")
ow = r()
oh = r()
ptx("add.s32", ow, c2[2], "7")
ptx("and.b32", ow, ow, "-8")
ptx("add.s32", oh, c2[3], "1")
ptx("and.b32", oh, oh, "-2")
c4 = rs(4)
ptx("ld.param.v4.b32", "{" + ", ".join(c4) + "}", "[p_cb0+64]")
bar = r()
ptx("shl.b32", bar, c4[0], "4")
xy = r()
ptx("or.b32", xy, y, x)
w("    setp.lo.u32 %%e1, %s, 64;" % xy)
hx32, hy32 = r(), r()
ptx("add.s32", hx32, hx, "32")
ptx("add.s32", hy32, hy, "32")
w("    setp.hs.u32 %%e2, %s, %s;" % (hx32, ow))
w("    setp.lo.u32 %%e3, %s, 64;" % y)
w("    and.pred %e3, %e3, %e2;")
w("    or.pred %e1, %e1, %e3;")
w("    setp.lo.u32 %%e4, %s, 64;" % x)
w("    setp.hs.u32 %%e5, %s, %s;" % (hy32, oh))
w("    and.pred %e4, %e4, %e5;")
w("    or.pred %e1, %e1, %e4;")
w("    and.pred %e2, %e2, %e5;")
w("    or.pred %e1, %e2, %e1;")
b24, b32 = r(), r()
ptx("add.s32", b24, bar, "24")
ptx("add.s32", b32, bar, "32")
w("    setp.hs.u32 %%e2, %s, %s;" % (hx, b24))
w("    setp.lo.u32 %%e3, %s, %s;" % (hx, b32))
w("    and.pred %e2, %e2, %e3;")
w("    or.pred %e1, %e2, %e1;")
s_, e_, e2_ = r(), r(), r()
ptx("add.s32", s_, hx32, bar)
w("    setp.hs.u32 %%e2, %s, %s;" % (s_, ow))
ptx("add.s32", e_, hx, "24")
ptx("add.s32", e2_, e_, bar)
w("    setp.lo.u32 %%e3, %s, %s;" % (e2_, ow))
w("    and.pred %e2, %e2, %e3;")
w("    or.pred %e1, %e2, %e1;")
w("    @!%e1 bra STORE;")
ptx("mov.b32", out[0], ONE)
ptx("mov.b32", out[1], "0")
ptx("mov.b32", out[2], ONE)

# ---- store -----------------------------------------------------------------------------------------------
w("STORE:")
ox, oy = r(), r()
ptx("add.s32", ox, c2[0], x)
ptx("add.s32", oy, c2[1], y)
ptx("ld.param.u64", "%ob", "[p_s32+0]")
ow_, oh_, od_, oe_, op_ = rs(5)
ptx("ld.param.u32", ow_, "[p_s32+16]")
ptx("ld.param.u32", oh_, "[p_s32+20]")
ptx("ld.param.u32", od_, "[p_s32+24]")
ptx("ld.param.u32", oe_, "[p_s32+28]")
ptx("ld.param.u32", op_, "[p_s32+36]")
ptx("setp.lt.u32", "%po", ox, ow_)
ptx("setp.lt.and.u32", "%po", oy, oh_, "%po")
ptx("setp.lt.and.u32", "%po", "0", od_, "%po")
oo = r()
ptx("mul.lo.s32", oo, ox, oe_)
oo2 = r()
ptx("mad.lo.s32", oo2, oy, op_, oo)
ptx("cvt.u64.u32", "%oa", oo2)
ptx("add.s64", "%oa", "%ob", "%oa")
if HDR:
    SCALE, MULT, ADD, SHIFT, BITS, STEP = "0f46800000", 1023, 8191, 14, 10, 10
else:
    SCALE, MULT, ADD, SHIFT, BITS, STEP = "0f45800000", 255, 2047, 12, 8, 8
word = r()
ptx("mov.b32", word, "0")
for c in range(3):
    sat = r()
    ptx("cvt.ftz.sat.f32.f32", sat, out[c])
    mul(sat, sat, SCALE)
    fl = r()
    ptx("cvt.rmi.u32.f32", fl, sat)
    ptx("mad.lo.u32", fl, fl, str(MULT), str(ADD))
    ptx("shr.u32", fl, fl, str(SHIFT))
    ptx("bfi.b32", word, fl, word, str(STEP * c), str(BITS))
# alpha is 1: 4096 (16384) -> 255 (HDR: 3) in the top field
if HDR:
    ptx("bfi.b32", word, "3", word, "30", "2")
else:
    ptx("bfi.b32", word, "255", word, "24", "8")
w("    @%po st.global.b32 [%oa], " + word + ";")
w("DONE:")
w("    ret;")
w("}")

decl = [
    "    .reg .pred %pa, %pn, %pw, %ps, %pm, %pd, %po, %e1, %e2, %e3, %e4, %e5;",
    f"    .reg .b32 %r<{NREG[0] + 1}>;",
    f"    .reg .b64 %q<{NQ[0] + 1}>, %b0, %a0, %wb, %sb, %bb, %wa, %ob, %oa;",
]
L[body_at:body_at] = decl

open(a.out, "w", newline="\n").write("\n".join(L) + "\n")
