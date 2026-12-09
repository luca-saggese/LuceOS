#!/usr/bin/env python3
"""sys_imports.py — what a Windows driver imports that NovaOS does not export yet

    sys_imports.py DRIVER.sys [DRIVER.sys ...] [--all] [--bundle]

Reads each driver's import directory (PE32+, any subsystem) and compares
it with the exports NovaOS's kernel gives drivers (kernel/nt/exports.h).
Prints, per driver, the imports missing by module (with --all, every
import, the missing ones marked), and a last line counting them; the
exit status is the number of drivers with something missing.  A driver
with nothing missing loads as far as its imports go.

With --bundle, account also for exports of the supplied PE files. This
assumes each dependency passes signature checks and can be loaded.
"""
import os, re, struct, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def exported():
    text = open(os.path.join(ROOT, 'kernel', 'nt', 'exports.h')).read()
    have = {}
    for m in re.finditer(r'^\s*NT_EXPORT(?:_DATA)?\(\s*([\w.-]+)\s*,\s*(\w+)\s*\)', text, re.M):
        have.setdefault(m.group(1).lower(), set()).add(m.group(2))
    return have


def pe_image(path):
    data = open(path, 'rb').read()
    if data[:2] != b'MZ':
        raise ValueError('not a PE file')
    pe = struct.unpack_from('<I', data, 0x3C)[0]
    if data[pe:pe + 4] != b'PE\0\0':
        raise ValueError('not a PE file')
    nsec, opt_size = struct.unpack_from('<H', data, pe + 6)[0], struct.unpack_from('<H', data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from('<H', data, opt)[0]
    if magic != 0x20B:
        raise ValueError('not a 64-bit image')
    secs = []
    for i in range(nsec):
        s = pe + 24 + opt_size + 40 * i
        vsize, va, rsize, raw = struct.unpack_from('<IIII', data, s + 8)
        secs.append((va, max(vsize, rsize), raw))

    def off(rva):
        for va, size, raw in secs:
            if va <= rva < va + size:
                return raw + rva - va
        raise ValueError(f'RVA {rva:#x} outside the sections')

    def cstr(rva):
        o = off(rva)
        return data[o:data.index(b'\0', o)].decode('ascii', 'replace')

    def directory(index):
        return struct.unpack_from('<II', data, opt + 112 + 8 * index)

    return data, off, cstr, directory


def imports(path):
    data, off, cstr, directory = pe_image(path)
    imp_rva, _ = directory(1)
    out = {}
    at = imp_rva
    while imp_rva:
        olt, _, _, name, iat = struct.unpack_from('<IIIII', data, off(at))
        if not name and not iat:
            break
        mod = cstr(name)
        lookup, names = olt or iat, []
        while True:
            t = struct.unpack_from('<Q', data, off(lookup))[0]
            if not t:
                break
            names.append(f'#{t & 0xFFFF}' if t >> 63 else cstr((t & 0x7FFFFFFF) + 2))
            lookup += 8
        out.setdefault(mod, []).extend(names)
        at += 20
    return out


def pe_sections(data):
    pe, = struct.unpack_from('<I', data, 0x3c)
    section_count, = struct.unpack_from('<H', data, pe + 6)
    optional_size, = struct.unpack_from('<H', data, pe + 20)
    for i in range(section_count):
        section = pe + 24 + optional_size + i * 40
        virtual_size, rva, raw_size = struct.unpack_from('<III', data, section + 8)
        flags, = struct.unpack_from('<I', data, section + 36)
        yield rva, rva + max(virtual_size, raw_size), flags


def pe_export_entries(path, *, include_rvas=False):
    """Return the names and kinds of direct exports, optionally with their RVAs."""
    data, off, cstr, directory = pe_image(path)
    export_rva, export_size = directory(0)
    if not export_rva or export_size < 40:
        return ({}, {}, {}) if include_rvas else ({}, {})
    ordinal_base, function_count, name_count, eat, ent, eot = struct.unpack_from(
        '<6I', data, off(export_rva) + 16
    )
    if max(function_count, name_count) > len(data) // 2:
        raise ValueError('invalid export counts')
    sections = list(pe_sections(data))
    ordinals = {}
    rvas = {}
    for i in range(function_count):
        rva = struct.unpack_from('<I', data, off(eat + 4 * i))[0]
        # The LuceOS driver loader currently rejects forwarded exports.
        if rva and not export_rva <= rva < export_rva + export_size:
            for start, end, flags in sections:
                if start <= rva < end:
                    ordinals[ordinal_base + i] = 'code' if flags & 0x20000000 else 'data'
                    rvas[ordinal_base + i] = rva
                    break
    names = {}
    for i in range(name_count):
        ordinal = struct.unpack_from('<H', data, off(eot + 2 * i))[0]
        if ordinal >= function_count:
            raise ValueError('export ordinal outside function table')
        if ordinal_base + ordinal in ordinals:
            name, = struct.unpack_from('<I', data, off(ent + 4 * i))
            names[cstr(name)] = ordinal_base + ordinal
    return (names, ordinals, rvas) if include_rvas else (names, ordinals)


def pe_export_ordinals(path):
    names, entries = pe_export_entries(path)
    return names, set(entries)


def pe_exports(path):
    names, ordinals = pe_export_ordinals(path)
    return set(names) | {f'#{ordinal}' for ordinal in ordinals}


def main():
    args = [a for a in sys.argv[1:] if a not in ('--all', '--bundle')]
    if not args:
        sys.exit(__doc__)
    show_all = '--all' in sys.argv
    have = exported()
    if '--bundle' in sys.argv:
        for path in args:
            try:
                # Built-in modules still resolve through the kernel's exports.
                mod = os.path.basename(path).lower()
                if mod not in have:
                    have[mod] = pe_exports(path)
            except (OSError, ValueError, struct.error):
                pass  # The import pass reports the bad or missing image.
    lacking_drivers = 0
    for path in args:
        try:
            imp = imports(path)
        except (OSError, ValueError, struct.error) as e:
            print(f'{path}: {e}')
            lacking_drivers += 1
            continue
        total = missing = 0
        print(f'{os.path.basename(path)}:')
        for mod in sorted(imp, key=str.lower):
            names = sorted(set(imp[mod]))
            lack = [n for n in names if n not in have.get(mod.lower(), set())]
            total += len(names)
            missing += len(lack)
            shown = names if show_all else lack
            if shown:
                print(f'  {mod}: ' + ', '.join(n + (' (missing)' if show_all and n in lack else '') for n in shown))
        print(f'  {missing} of {total} imports missing')
        lacking_drivers += missing > 0
    return lacking_drivers


if __name__ == '__main__':
    sys.exit(main())
