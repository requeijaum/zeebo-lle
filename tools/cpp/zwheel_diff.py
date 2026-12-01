#!/usr/bin/env python3
"""Compara dois dumps de estado da bancada Z-Wheel LLE.

Uso:
    ZWHEEL_LLE_DUMP_JSON=/tmp/a.json ./test_zwheel_boot_lle
    ZWHEEL_LLE_DUMP_JSON=/tmp/b.json ./test_zwheel_boot_lle   # com outra env
    python3 zwheel_diff.py /tmp/a.json /tmp/b.json

Mostra contadores, campos do pApplet, objetos criados que só existem de um
lado e CLSIDs pedidos ao shell com contagens diferentes.
"""
import json
import sys


def load(path):
    with open(path, "r", encoding="utf-8") as fh:
        return json.load(fh)


def main(argv):
    if len(argv) != 3:
        print(__doc__)
        return 2
    a, b = load(argv[1]), load(argv[2])
    print(f"{'campo':22s} {argv[1]:>14s} {argv[2]:>14s}")
    for key in ("draws", "frames", "pixels", "texts", "applet"):
        if a.get(key) != b.get(key):
            print(f"{key:22s} {str(a.get(key)):>14s} {str(b.get(key)):>14s}")
    for key in sorted(k for k in a if k.startswith("applet_")):
        if a.get(key) != b.get(key):
            print(f"{key:22s} {str(a.get(key)):>14s} {str(b.get(key)):>14s}")

    ca = {(c[0], c[1]): c for c in a.get("created", [])}
    cb = {(c[0], c[1]): c for c in b.get("created", [])}
    print(f"\ncriados: {len(ca)} x {len(cb)}")
    for key in sorted(set(ca) - set(cb)):
        print(f"  so em A: clsid={key[0]} obj={key[1]} by={ca[key][3]}")
    for key in sorted(set(cb) - set(ca)):
        print(f"  so em B: clsid={key[0]} obj={key[1]} by={cb[key][3]}")

    ka, kb = a.get("clsid_calls", {}), b.get("clsid_calls", {})
    diff = [(k, ka.get(k, 0), kb.get(k, 0)) for k in sorted(set(ka) | set(kb))
            if ka.get(k, 0) != kb.get(k, 0)]
    print("\npedidos ao shell que mudaram:")
    for clsid, na, nb in diff:
        print(f"  {clsid}  A={na}  B={nb}")
    if not diff:
        print("  (nenhum)")

    la, lb = a.get("ci_log", []), b.get("ci_log", [])
    if la or lb:
        first = next((i for i, (x, y) in enumerate(zip(la, lb)) if x != y), None)
        print(f"\nCreateInstance: {len(la)} x {len(lb)} chamadas")
        if first is None:
            print(f"  sequencias iguais ate {min(len(la), len(lb))}")
        else:
            print(f"  primeira divergencia no indice {first}:")
            for k in range(max(0, first - 2), min(max(len(la), len(lb)), first + 3)):
                xa = la[k] if k < len(la) else None
                xb = lb[k] if k < len(lb) else None
                mark = " " if xa == xb else ">"
                print(f"   {mark} #{k} A={xa} B={xb}")

    ma, mb = set(a.get("missed", [])), set(b.get("missed", []))
    if ma != mb:
        print(f"\nausentes so em A: {sorted(ma - mb)}")
        print(f"ausentes so em B: {sorted(mb - ma)}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
