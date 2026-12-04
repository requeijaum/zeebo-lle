#!/usr/bin/env python3
"""Renderizador offline do despejo GL (ZWHEEL_LLE_GL_DUMP=dir) do tectoy.

Le dir/events.jsonl + blobs, reconstroi pilha de matrizes, texturas (ATC/RGB/RGBA) e arrays,
e rasteriza com z-buffer (ES 1.0, ponto fixo 16.16). Prototipo: sem stencil, sem iluminacao,
projecao simetrica com FOV configuravel (os 4 primeiros argumentos de glFrustumx chegam 0).

uso: gl_dump_render.py DIR saida.png [--fov 40] [--frame N]   (frame = indice da chamada glClear/Frustum que inicia o quadro)
"""
import argparse
import json
import math
import os
import struct
import sys

import numpy as np
from PIL import Image

W, H = 640, 480


def atc_decode(data, w, h, alpha):
    bs = 16 if alpha else 8
    out = np.zeros((h, w, 4), np.uint8)
    out[..., 3] = 255
    bw, bh = max(1, w // 4), max(1, h // 4)
    off = 0
    for by in range(bh):
        for bx in range(bw):
            blk = data[off:off + bs]
            off += bs
            if len(blk) < bs:
                return out
            if alpha:
                a64 = struct.unpack("<Q", blk[:8])[0]
                cb = blk[8:]
            else:
                a64 = None
                cb = blk
            c0, c1, idx = struct.unpack("<HHI", cb)

            def x565(c):
                return np.array([((c >> 11) & 31) * 255 // 31, ((c >> 5) & 63) * 255 // 63, (c & 31) * 255 // 31], np.int32)

            def x555(c):
                return np.array([((c >> 10) & 31) * 255 // 31, ((c >> 5) & 31) * 255 // 31, (c & 31) * 255 // 31], np.int32)

            if c0 & 0x8000:
                a = x555(c0 & 0x7FFF)
                b = x565(c1)
                pal = [np.zeros(3, np.int32), np.clip(a - b // 4, 0, 255), a, b]
            else:
                a = x555(c0)
                b = x565(c1)
                pal = [a, (5 * a + 3 * b) // 8, (3 * a + 5 * b) // 8, b]
            for t in range(16):
                px, py = bx * 4 + (t & 3), by * 4 + (t >> 2)
                if px < w and py < h:
                    out[py, px, :3] = pal[(idx >> (2 * t)) & 3]
                    if alpha:
                        out[py, px, 3] = ((a64 >> (4 * t)) & 15) * 17
    return out


def mat_mul(a, b):
    return (a.reshape(4, 4).T @ b.reshape(4, 4).T).T.reshape(16) if False else (np.array(a).reshape(4, 4, order="F") @ np.array(b).reshape(4, 4, order="F")).reshape(16, order="F")


def to_mat(m):
    return np.array(m, np.float64).reshape(4, 4, order="F")


def frustum(l, r, b, t, n, f):
    return np.array([[2 * n / (r - l), 0, (r + l) / (r - l), 0],
                     [0, 2 * n / (t - b), (t + b) / (t - b), 0],
                     [0, 0, -(f + n) / (f - n), -2 * f * n / (f - n)],
                     [0, 0, -1, 0]], np.float64)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("out")
    ap.add_argument("--fov", type=float, default=40.0)
    ap.add_argument("--first", type=int, default=0, help="primeiro evento do quadro a desenhar (apos as texturas)")
    ap.add_argument("--frame", type=int, default=-1, help="desenha so o quadro K (quadros delimitados por glClear; 0 = primeiro)")
    ap.add_argument("--vp", default="640x480", help="tamanho do viewport, ex.: 640x330")
    a = ap.parse_args()
    global W, H
    W, H = (int(x) for x in a.vp.split('x'))
    ev = [json.loads(l) for l in open(os.path.join(a.dir, "events.jsonl"))]

    def blob(i):
        return open(os.path.join(a.dir, "blob%d.bin" % i), "rb").read()

    tex = {}
    bound = 0
    next_id = 1
    mode = 0x1700
    stk = {0x1700: [np.eye(4)], 0x1701: [np.eye(4)], 0x1702: [np.eye(4)]}
    color = np.array([1, 1, 1, 1.0])
    tex_on = False
    fb = np.zeros((H, W, 4), np.float32)
    fb[..., 3] = 1
    zb = np.full((H, W), 1e30, np.float32)
    ndraw = 0
    frame = -1
    for e in ev:
        f, p = e["f"], e["a"]
        if f == "glClear":
            frame += 1
        if f == "glGenTextures":
            next_id += p[0]
        elif f == "glBindTexture":
            bound = p[1]
        elif f == "glTexImage2D" and p[1] == 0 and "blob" in e and e["blob"] >= 0:
            w, h, fmt, ty = p[3], p[4], p[6], p[7]
            raw = blob(e["blob"])
            ch = {0x1907: 3, 0x1908: 4, 0x190a: 2}.get(fmt, 1)
            if ty in (0x8363,):
                v = np.frombuffer(raw, "<u2").reshape(h, w)
                img = np.stack([(v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31, np.full_like(v, 255)], -1).astype(np.uint8)
            else:
                arr = np.frombuffer(raw, np.uint8)[: w * h * ch].reshape(h, w, ch)
                img = np.zeros((h, w, 4), np.uint8)
                img[..., 3] = 255
                if ch >= 3:
                    img[..., :3] = arr[..., :3]
                if ch == 4:
                    img[..., 3] = arr[..., 3]
                if ch == 1:
                    img[..., :3] = arr
            tex[bound] = img
        elif f == "glCompressedTexImage2D" and p[1] == 0 and "blob" in e and e["blob"] >= 0:
            tex[bound] = atc_decode(blob(e["blob"]), p[3], p[4], p[2] == 0x8C93)
        elif f == "glMatrixMode":
            mode = p[0]
        elif f == "glLoadIdentity":
            stk[mode][-1] = np.eye(4)
        elif f == "glLoadMatrixx":
            stk[mode][-1] = to_mat(e["m"]) / np.where(True, 1, 1) / 1.0 * 1.0
            stk[mode][-1] = stk[mode][-1] / 65536.0
        elif f == "glMultMatrixx":
            stk[mode][-1] = stk[mode][-1] @ (to_mat(e["m"]) / 65536.0)
        elif f == "glPushMatrix":
            stk[mode].append(stk[mode][-1].copy())
        elif f == "glPopMatrix":
            if len(stk[mode]) > 1:
                stk[mode].pop()
        elif f == "glTranslatex":
            t = np.eye(4); t[:3, 3] = np.array([(v - (1 << 32) if v >= (1 << 31) else v) for v in p[:3]]) / 65536.0
            stk[mode][-1] = stk[mode][-1] @ t
        elif f == "glRotatex":
            sg = lambda v: (v - (1 << 32) if v >= (1 << 31) else v) / 65536.0
            ang, ax = math.radians(sg(p[0])), np.array([sg(p[1]), sg(p[2]), sg(p[3])])
            nrm_ = np.linalg.norm(ax)
            if nrm_ > 1e-9:
                x_, y_, z_ = ax / nrm_
                c_, s_ = math.cos(ang), math.sin(ang)
                r = np.eye(4)
                r[:3, :3] = [[c_ + x_*x_*(1-c_), x_*y_*(1-c_) - z_*s_, x_*z_*(1-c_) + y_*s_],
                             [y_*x_*(1-c_) + z_*s_, c_ + y_*y_*(1-c_), y_*z_*(1-c_) - x_*s_],
                             [z_*x_*(1-c_) - y_*s_, z_*y_*(1-c_) + x_*s_, c_ + z_*z_*(1-c_)]]
                stk[mode][-1] = stk[mode][-1] @ r
        elif f == "glScalex":
            sc = np.eye(4); sc[0, 0], sc[1, 1], sc[2, 2] = [(v - (1 << 32) if v >= (1 << 31) else v) / 65536.0 for v in p[:3]]
            stk[mode][-1] = stk[mode][-1] @ sc
        elif f == "glFrustumx":
            n_, f_ = p[4] / 65536.0, p[5] / 65536.0
            if any(p[:4]):
                l_, r_, b_, t_ = (x / 65536.0 for x in p[:4])
                stk[0x1701][-1] = frustum(l_, r_, b_, t_, n_, f_)
            else:
                top = n_ * math.tan(math.radians(a.fov) / 2)
                stk[0x1701][-1] = frustum(-top * W / H, top * W / H, -top, top, n_, f_)
        elif f == "glColor4x":
            color = np.array(p[:4]) / 65536.0
        elif f == "glEnable" and p[0] == 0xDE1:
            tex_on = True
        elif f == "glDisable" and p[0] == 0xDE1:
            tex_on = False
        elif f == "glClear" and (a.frame < 0 or frame == a.frame):
            fb[...] = 0
            fb[..., 3] = 1
            zb[...] = 1e30
        elif f in ("glDrawElements", "glDrawArrays") and "v" in e and e["n"] >= a.first and (a.frame < 0 or frame == a.frame):
            v = e["v"]
            vb = blob(v["blob"])
            if v["type"] == 0x140C:
                pos = np.frombuffer(vb, "<i4").astype(np.float64) / 65536.0
                es = v["stride"] // 4
                pos = pos.reshape(-1, es)[:, : v["size"]]
            else:
                continue
            if f == "glDrawElements":
                ib = np.frombuffer(blob(e["idx"]), "<u2" if p[2] == 0x1403 else "<u1").astype(np.int64)
            else:
                ib = np.arange(p[1], p[1] + p[2]) - v["first"]
            uv = None
            t0 = e.get("t0")
            if t0 and tex_on and t0["type"] == 0x140C:
                u = np.frombuffer(blob(t0["blob"]), "<i4").astype(np.float64) / 65536.0
                uv = u.reshape(-1, t0["stride"] // 4)[:, :2]
            mvp = stk[0x1701][-1] @ stk[0x1700][-1]
            vv = np.hstack([pos, np.ones((len(pos), 1))])
            if pos.shape[1] == 2:
                vv = np.hstack([pos, np.zeros((len(pos), 1)), np.ones((len(pos), 1))])
            cl = vv @ mvp.T
            mode_d = p[0] if f == "glDrawElements" else p[0]
            tris = []
            if mode_d == 4:
                tris = [(ib[i], ib[i + 1], ib[i + 2]) for i in range(0, len(ib) - 2, 3)]
            elif mode_d == 5:
                tris = [((ib[i], ib[i + 1], ib[i + 2]) if i % 2 == 0 else (ib[i + 1], ib[i], ib[i + 2])) for i in range(len(ib) - 2)]
            elif mode_d == 6:
                tris = [(ib[0], ib[i], ib[i + 1]) for i in range(1, len(ib) - 1)]
            img = tex.get(bound) if (uv is not None) else None
            for (i0, i1, i2) in tris:
                try:
                    c = cl[[i0, i1, i2]]
                except IndexError:
                    continue
                if np.any(c[:, 3] <= 1e-6):
                    continue
                s = c[:, :3] / c[:, 3:4]
                sx = (s[:, 0] * 0.5 + 0.5) * W
                sy = (1 - (s[:, 1] * 0.5 + 0.5)) * H
                sz = s[:, 2]
                minx, maxx = int(max(0, math.floor(sx.min()))), int(min(W - 1, math.ceil(sx.max())))
                miny, maxy = int(max(0, math.floor(sy.min()))), int(min(H - 1, math.ceil(sy.max())))
                if minx > maxx or miny > maxy:
                    continue
                d = (sy[1] - sy[2]) * (sx[0] - sx[2]) + (sx[2] - sx[1]) * (sy[0] - sy[2])
                if abs(d) < 1e-9:
                    continue
                gx, gy = np.meshgrid(np.arange(minx, maxx + 1) + 0.5, np.arange(miny, maxy + 1) + 0.5)
                l0 = ((sy[1] - sy[2]) * (gx - sx[2]) + (sx[2] - sx[1]) * (gy - sy[2])) / d
                l1 = ((sy[2] - sy[0]) * (gx - sx[2]) + (sx[0] - sx[2]) * (gy - sy[2])) / d
                l2 = 1 - l0 - l1
                m = (l0 >= 0) & (l1 >= 0) & (l2 >= 0)
                if not m.any():
                    continue
                z = l0 * sz[0] + l1 * sz[1] + l2 * sz[2]
                zs = zb[miny:maxy + 1, minx:maxx + 1]
                m &= z < zs
                if not m.any():
                    continue
                if img is not None:
                    ih, iw = img.shape[:2]
                    # perspectiva correta
                    iw0, iw1, iw2 = 1 / c[0, 3], 1 / c[1, 3], 1 / c[2, 3]
                    den = l0 * iw0 + l1 * iw1 + l2 * iw2
                    uu = (l0 * uv[i0, 0] * iw0 + l1 * uv[i1, 0] * iw1 + l2 * uv[i2, 0] * iw2) / den
                    vv_ = (l0 * uv[i0, 1] * iw0 + l1 * uv[i1, 1] * iw1 + l2 * uv[i2, 1] * iw2) / den
                    tx = (np.mod(uu, 1.0) * iw).astype(int) % iw
                    ty_ = (np.mod(vv_, 1.0) * ih).astype(int) % ih
                    px = img[ty_, tx].astype(np.float32) / 255.0 * color
                    m &= px[..., 3] > 0.5
                else:
                    px = np.broadcast_to(color.astype(np.float32), (*m.shape, 4))
                reg = fb[miny:maxy + 1, minx:maxx + 1]
                reg[m] = px[m]
                zs[m] = z[m]
            ndraw += 1
    Image.fromarray((np.clip(fb[..., :3], 0, 1) * 255).astype(np.uint8)).save(a.out)
    print("desenhos:", ndraw, "texturas:", len(tex), "->", a.out)


if __name__ == "__main__":
    sys.exit(main())
