#!/usr/bin/env python3
"""Diff the reserved memory map of the built DTB against the vendor FDT.

A reservation that is missing, short, or at the wrong address means the kernel
will happily allocate out of memory that BL31, the TEE, GenieZone or the modem
is still executing from.  The symptom is not a clean failure, so the map is
compared mechanically rather than eyeballed.
"""
import argparse
import os
import re
import subprocess
import sys

# Self-locating: script lives at the kernel tree root; the built DTB is the
# O=out artifact produced by build.sh (run ./build.sh first).
HERE = os.path.dirname(os.path.abspath(__file__))
VENDOR = os.path.join(HERE, "fdt")
BUILT = os.path.join(HERE, "out/arch/arm64/boot/dts/mediatek/",
                     "mt6991-realme-rmx6688.dtb")

# Deliberate differences, asserted rather than ignored.
VENDOR_PSTORE = "mblock-2-pstore"
OURS_RAMOOPS = "ramoops"
FB = "mblock-16-framebuffer"


def regions(dtb):
    def get(option, node, *prop):
        return subprocess.check_output(['fdtget', option, dtb, node, *prop],
                                       text=True).strip()

    out, dynamic = {}, {}
    for key in ('#address-cells', '#size-cells'):
        if get('-tx', '/reserved-memory', key) != '2':
            sys.exit(f'{dtb}: unexpected {key}')
    for child in get('-l', '/reserved-memory').split():
        node = "/reserved-memory/" + child
        props = get('-p', node).split()
        if 'status' in props and get('-ts', node, 'status') not in ('ok', 'okay'):
            continue
        name = re.sub(r"@[0-9a-fA-F]+$", "", child)
        if name in out or name in dynamic:
            sys.exit(f'{dtb}: duplicate region {name}')
        if 'reg' not in props:
            if 'size' not in props:
                sys.exit(f'{dtb}: no size or reg: {node}')
            dynamic[name] = {k: get('-tx', node, k) for k in
                             ('size', 'alignment', 'alloc-ranges', 'no-map',
                              'reusable', 'compatible') if k in props}
            continue
        w = get('-tx', node, 'reg').split()
        if len(w) != 4:
            sys.exit(f'{dtb}: malformed or multi-range reg: {node}')
        hi, lo, shi, slo = (int(x, 16) for x in w)
        out[name] = ((hi << 32) | lo, (shi << 32) | slo, "no-map" in props)
        if not out[name][1]:
            sys.exit(f'{dtb}: zero-length reg: {node}')
        expected = {'fb-console': 'mediatek,framebuffer',
                    'drm-fb-pool': 'shared-dma-pool', 'ramoops': 'ramoops'}
        if name in expected and (get('-ts', node, 'compatible') != expected[name]
                                 or 'reusable' in props):
            sys.exit(f'{dtb}: wrong replacement attributes: {node}')
    return out, dynamic


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vendor', default=VENDOR)
    parser.add_argument('--built', default=BUILT)
    args = parser.parse_args()
    van, vendor_dynamic = regions(args.vendor)
    our, dynamic = regions(args.built)
    if not van or not our:
        sys.exit("could not read reserved-memory from both trees")
    print(f'active fixed: vendor={len(van)} built={len(our)}')
    print('built dynamic (placement deferred):', ', '.join(sorted(dynamic)))
    problems = []
    end = 0
    for (start, size, _), name in sorted((v, k) for k, v in our.items()):
        if start < end:
            problems.append(f'OVERLAP   {name} at 0x{start:x}')
        end = max(end, start + size)

    # Only DPMAIF dynamic reservations are carried over to mainline.
    for name in ('mkp-kernel-code-protection-memory', 'ssmr-reserved-cma-memory'):
        vendor_dynamic.pop(name, None)
    for name in sorted(vendor_dynamic.keys() | dynamic.keys()):
        if vendor_dynamic.get(name) != dynamic.get(name):
            problems.append(f'DYNAMIC   {name}: {vendor_dynamic.get(name)} vs {dynamic.get(name)}')

    if van.pop(FB, None) != (0xfd6b0000, 0x2940000, False):
        problems.append('unexpected vendor framebuffer')
    van['fb-console'] = (0xfd6b0000, 0xdc0000, True)
    van['drm-fb-pool'] = (0xfe470000, 0x3000000, True)
    if VENDOR_PSTORE not in van:
        sys.exit('missing vendor pstore')
    van[OURS_RAMOOPS] = van.pop(VENDOR_PSTORE)

    for name, (addr, size, nomap) in sorted(van.items()):
        if name not in our:
            problems.append("MISSING   %s @ 0x%x (0x%x bytes)" % (name, addr, size))
            continue
        oaddr, osize, onomap = our[name]
        if (oaddr, osize) != (addr, size):
            problems.append(
                "MISMATCH  %s vendor 0x%x/0x%x vs ours 0x%x/0x%x"
                % (name, addr, size, oaddr, osize))
        if onomap != nomap:
            problems.append("NO-MAP    %s expected=%s ours=%s"
                            % (name, nomap, onomap))

    for name in sorted(set(our) - set(van)):
        problems.append("EXTRA     %s (not in vendor tree)" % name)

    if problems:
        print("\n%d PROBLEM(S):" % len(problems))
        for p in problems:
            print("  " + p)
        return 1

    print('RMX6688 layout OK: pstore -> ramoops; framebuffer split (+20.5 MiB)')
    return 0


if __name__ == "__main__":
    sys.exit(main())
