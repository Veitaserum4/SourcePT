#!/usr/bin/env python3
"""Give one variant's C symbols a prefix, for the all-in-one build (meson -Dgame=all).

Each variant of the proxy is compiled into its own C++ namespace, so its C++
symbols are its own. What is left are its C symbols: the DLL's entry points
(DllMain, CreateInterface, the openremix_* exports), the hooks written in
assembly and the LZMA decoder. Every object of the variant gets the same
renaming, definitions and references alike, and the result is one archive:

  CreateInterface -> <prefix>CreateInterface   (x86: _CreateInterface -> _<prefix>CreateInterface)

src/dispatch.cpp calls the variants by these names.
"""
import argparse
import os
import subprocess
import sys
import tempfile


def renamed(name, prefix, underscore):
    """The symbol with the prefix after its decoration (x86: '_', or '@' of a fastcall)."""
    lead = name[0] if underscore and name[0] in '_@' else ''
    return lead + prefix + name[len(lead):]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--prefix', required=True)
    parser.add_argument('--nm', required=True)
    parser.add_argument('--objcopy', required=True)
    parser.add_argument('--ar', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--underscore', action='store_true', help='C symbols carry a leading underscore (x86)')
    parser.add_argument('objects', nargs='+')
    args = parser.parse_args()

    mangled = ('__Z' if args.underscore else '_Z')
    names = set()
    for obj in args.objects:
        listing = subprocess.run([args.nm, '-f', 'sysv', '-g', '--defined-only', obj], check=True,
                                 capture_output=True, text=True)
        for line in listing.stdout.splitlines():
            parts = [part.strip() for part in line.split('|')]
            if len(parts) != 7:
                continue
            name, kind, section = parts[0], parts[2], parts[6]
            # Strong definitions of C symbols in the object's own sections.
            # C++ symbols (and what the compiler derives from them:
            # thread-local controls, reference pointers) are the variant's own
            # by its namespace. What sits in a section of its own (".rdata$x":
            # the system headers' constants, inline functions) is the same in
            # every variant, and the linker keeps one copy by that section's
            # name: renamed, the other variants would be left without theirs.
            if kind not in 'TDBRSC' or '$' in section or name.startswith('.') or name.startswith(mangled) or '_Z' in name:
                continue
            names.add(name)
    if not names:
        sys.exit('no C symbols found: wrong nm, or wrong objects?')

    pairs = []
    sections = []
    for name in sorted(names):
        new = renamed(name, args.prefix, args.underscore)
        pairs.append((name, new))
        # x64: a reference through the symbol's pointer (.refptr.<symbol>, in a
        # section of that name, of which the linker keeps one copy) must be the
        # variant's own too: the pointer and its section are renamed alike.
        pairs.append(('.refptr.' + name, '.refptr.' + new))
        sections.append(f'--rename-section=.rdata$.refptr.{name}=.rdata$.refptr.{new}')

    out = os.path.abspath(args.out)
    with tempfile.TemporaryDirectory(dir=os.path.dirname(out)) as work:
        table = os.path.join(work, 'symbols.txt')
        with open(table, 'w') as f:
            f.writelines(f'{old} {new}\n' for old, new in pairs)
        copies = []
        for index, obj in enumerate(args.objects):
            copy = os.path.join(work, f'{index:03d}_{os.path.basename(obj)}')
            subprocess.run([args.objcopy, '--redefine-syms=' + table] + sections + [obj, copy], check=True)
            copies.append(copy)
        if os.path.exists(out):
            os.remove(out)
        subprocess.run([args.ar, 'crs', out] + copies, check=True)
    return 0


if __name__ == '__main__':
    sys.exit(main())
