#!/usr/bin/env python3
"""Check imports on an AArch64 shared library with IL2CPP pointer relocations."""

import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def metadata(aliases=False, callbacks=False, assembly=b"Demo.dll", shared=False):
    data = bytearray(264)
    struct.pack_into("<II", data, 0, 0xFAB11BAF, 31)

    def section(index, contents):
        struct.pack_into("<II", data, 8 + index * 8, len(data), len(contents))
        data.extend(contents)

    names = b"\0" + assembly + b"\0Demo\0Run\0Missing\0"
    result_type = 0x70000000 if aliases else -1
    if aliases:
        names += b"System\0Object\0Duplicate\0Value\0"
    methods = [(b"Run", 0, 0x06000001), (b"Missing", 0, 0x06000002)]
    if shared:
        names += b"Other\0"
        methods[1] = (b"Missing", 1, 0x06000002)
    if callbacks:
        names += b"MonoPInvokeCallbackAttribute\0UnmanagedCallersOnlyAttribute\0.ctor\0"
        methods.extend([(b".ctor", 1, 0x06000004), (b".ctor", 2, 0x06000003)])
        # Two callbacks and one malformed attribute. Only Run has a wrapper.
        section(24, b"\x01" + struct.pack("<I", 2) + b"\x01" + struct.pack("<I", 3) + b"\x01")
        section(25, b"".join(struct.pack("<II", 0x06000001 + i, 5 * i) for i in range(3)))
    section(2, names)
    section(5, b"".join(struct.pack("<IiiIiiIHHHH", names.index(name), owner, result_type,
                                    0, -1, -1, token, 6, 0, 0, 0)
                        for name, owner, token in methods))
    types = []

    def add_type(name, namespace, byval, parent=-1, method_count=0, field_count=0, start=0):
        types.append(struct.pack("<IIiiiiiIiiiiiiii8HII", names.index(name + b"\0"),
                                 names.index(namespace + b"\0"), byval, -1, parent, -1, -1,
                                 0, 0 if field_count else -1, start if method_count else -1,
                                 -1, -1, -1, -1, -1, -1,
                                 method_count, 0, field_count, 0, 0, 0, 0, 0, 0, 0x02000001 + len(types)))

    add_type(b"Demo", b"", 0, result_type, 1 if shared else 2, 1 if aliases else 0)
    if shared:
        add_type(b"Other", b"", 1, method_count=1, start=1)
    if callbacks:
        add_type(b"MonoPInvokeCallbackAttribute", b"", 1, method_count=1, start=2)
        add_type(b"UnmanagedCallersOnlyAttribute", b"", 2, method_count=1, start=3)
    if aliases:
        section(11, struct.pack("<IiI", names.index(b"Value"), result_type, 0x04000001))
        add_type(b"Object", b"System", result_type)
        add_type(b"Duplicate", b"System", result_type)
    section(19, b"".join(types))
    section(20, struct.pack("<IiiIiIiIiI", 1, 0, 0, len(types), -1, 0, -1, 0x20000001,
                            0 if callbacks else -1, 3 if callbacks else 0))
    return data


def library(image_base=0, assembly=b"Demo.dll", shared=False):
    data = bytearray(0x3000)
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\2\1\1", 3, 183, 1,
                     image_base + 0x1020, 64, 0x2800, 0, 64, 56, 2, 64, 7, 1)
    for i, (flags, offset, va, size) in enumerate([(5, 0, 0, 0x2000),
                                                   (6, 0x2000, 0x4000, 0x800)]):
        va += image_base
        struct.pack_into("<II6Q", data, 64 + i * 56, 1, flags, offset, va, va,
                         size, size, 0x1000)
    strings = b"\0.shstrtab\0.text\0.data\0.dynstr\0.dynsym\0.rela.dyn\0"
    data[0x200:0x200 + len(strings)] = strings
    data[0x2e0:0x2e6] = b"\0puts\0"
    struct.pack_into("<IBBHQQ", data, 0x318, 1, 0x12, 0, 0, 0, 0)
    data[0x1020:0x1024] = bytes.fromhex("c0035fd6")
    # One reverse wrapper and one module. Only the first method has native code.
    struct.pack_into("<Q", data, 0x2000, 1)
    struct.pack_into("<Q", data, 0x2010, 1)
    struct.pack_into("<Q", data, 0x2048, 2)
    struct.pack_into("<Q", data, 0x2070, 1)
    struct.pack_into("<II", data, 0x2120, 0x06000001, 0)
    data[0x2080:0x2081 + len(assembly)] = assembly + b"\0"
    pointers = [(0x4008, 0x4100), (0x4018, 0x4020), (0x4020, 0x4040), (0x4040, 0x4080),
                (0x4050, 0x4100), (0x4078, 0x4120), (0x4100, 0x1020)]
    if shared:
        pointers.append((0x4108, 0x1020))
    relocs = []
    for site, target in pointers:
        if image_base:
            struct.pack_into("<Q", data, site - 0x2000, image_base + target)
        else:
            relocs.append((site, 1027, target))  # R_AARCH64_RELATIVE
    relocs.append((image_base + 0x4180, (1 << 32) | 1025, 0))
    for i, reloc in enumerate(relocs):
        struct.pack_into("<QQq", data, 0x400 + 24 * i, *reloc)
    for i, (name, kind, flags, va, offset, size, link, entsize) in enumerate([
        (b".shstrtab", 3, 0, 0, 0x200, len(strings), 0, 0),
        (b".text", 1, 6, 0x1000, 0x1000, 0x100, 0, 0),
        (b".data", 1, 3, 0x4000, 0x2000, 0x800, 0, 0),
        (b".dynstr", 3, 2, 0x2e0, 0x2e0, 6, 0, 0),
        (b".dynsym", 11, 2, 0x300, 0x300, 48, 4, 24),
        (b".rela.dyn", 4, 2, 0x400, 0x400, 24 * len(relocs), 5, 24),
    ], 1):
        if flags:
            va += image_base
        struct.pack_into("<II4QIIQQ", data, 0x2800 + 64 * i, strings.index(name),
                         kind, flags, va, offset, size, link, 0, 8, entsize)
    return data


def main():
    root = Path(__file__).resolve().parents[1]
    # Windows ships r2.bat as a wrapper. Pass the multiline command directly to the executable.
    r2 = "radare2.exe" if sys.platform == "win32" else "r2"
    ext = {"darwin": "dylib", "win32": "dll"}.get(sys.platform, "so")
    plugin = (Path(sys.argv[1]) if len(sys.argv) > 1 else
              root / "src/r2" / f"core_r2unity.{ext}").resolve()
    cli = (Path(sys.argv[2]) if len(sys.argv) > 2 else root / "r2unity").resolve()
    with tempfile.TemporaryDirectory() as directory:
        (Path(directory) / "global-metadata.dat").write_bytes(metadata())
        (Path(directory) / "libil2cpp.so").write_bytes(library())

        def run(commands, base=0, binary="libil2cpp.so"):
            output = subprocess.check_output(
                [r2, "-NN", "-q", "-B", hex(base), "-c",
                 f"'L {plugin.as_posix()}\n{commands}", binary],
                cwd=directory, text=True, timeout=30)
            return [json.loads(line) for line in output.splitlines()]

        before, classes, after, bins = run("oj;r2unity-cj;oj;r2unity-L;obj")
        assert classes["has_ptrs"] and classes["code_gen_modules"] == 0x4020
        assert before == after, (before, after)
        assert len(bins) == 1, bins

        if "afio" in subprocess.check_output([r2, "-NNqc", "afi?", "malloc://16"], text=True):
            ownership = "afim" in subprocess.check_output([r2, "-NNqc", "afi?", "malloc://16"], text=True)
            for assembly, tag in [(b"Assembly-CSharp.dll", "app"), (b"System.Core.dll", "sys"),
                                  (b"Newtonsoft.Json.dll", "lib"), (b"Demo.dll", "unk")]:
                (Path(directory) / "global-metadata.dat").write_bytes(metadata(assembly=assembly))
                (Path(directory) / "libil2cpp.so").write_bytes(library(assembly=assembly))
                first, second = run("s 0x11020;af;r2unity-A;afij;afio rt;r2unity-s;afij", 0x10000)
                assert first[0].get("origin", "unk") == tag, (assembly, first)
                assert second[0]["origin"] == "rt"
                if ownership:
                    for row in (first[0], second[0]):
                        assert row["module"] == assembly.decode() and row["object"] == "Demo", row

            if ownership:
                (Path(directory) / "global-metadata.dat").write_bytes(metadata(shared=True))
                (Path(directory) / "libil2cpp.so").write_bytes(library(shared=True))
                first, second = run("s 0x1020;af;r2unity-A;afij;afim manual;afic Type;r2unity-s;afij")
                assert first[0]["module"] == "Demo.dll" and "object" not in first[0], first
                assert second[0]["module"] == "manual" and second[0]["object"] == "Type", second
                (Path(directory) / "global-metadata.dat").write_bytes(metadata())
                (Path(directory) / "libil2cpp.so").write_bytes(library())

        # A direct import must preserve existing members and the current seek.
        setup = "s 0x1030;ic+ Demo..Existing int;"
        expected, = run(setup + ".r2unity-c*;icj")
        first, again, seek = run(setup + "r2unity-A;icj;r2unity-A;icj;?vi $$")
        assert expected == first == again and seek == 0x1030

        # A sparse byvalTypeIndex can refer to row zero. An unresolved
        # method still belongs in JSON, including its type fallback.
        data = metadata()
        methods = struct.unpack_from("<I", data, 8 + 5 * 8)[0]
        types = struct.unpack_from("<I", data, 8 + 19 * 8)[0]
        struct.pack_into("<i", data, types + 8, 0x123456)
        struct.pack_into("<i", data, methods + 8, 0x123456)
        struct.pack_into("<i", data, methods + 36 + 8, 0x777)
        (Path(directory) / "global-metadata.dat").write_bytes(data)
        symbols, comments = run("r2unity-sj;r2unity-AA;CCj")
        assert [m["return_type"] for m in symbols["methods"]] == ["Demo", "type_index.1911"]
        assert any(c["offset"] == 0x1020 and "Demo.Run(this;):Demo" in c["name"]
                   for c in comments)

        # Both frontends must select the first duplicate row. The CLI keeps
        # the full name while the plugin reuses the C# alias in signatures.
        path = Path(directory) / "global-metadata.dat"
        path.write_bytes(metadata(aliases=True))
        listing = json.loads(subprocess.check_output([str(cli), "-c", "-j", str(path)], timeout=30))
        assert [c["base"] for c in listing["classes"]] == ["System.Object", None, None]
        classes, symbols = run("r2unity-cj;r2unity-sj")
        assert classes["classes"][0]["base"] == "object"
        assert [m["return_type"] for m in symbols["methods"]] == ["object", "object"]
        assert all(m["signature"].endswith("):object") for m in symbols["methods"])

        # Merge a class with existing inheritance, a manually placed method,
        # and a field whose type should be updated. Reimport must be idempotent.
        setup = "s 0x1030;ic+ Demo:Manual;ic+ Demo.Run_0 private;ic+ Demo..Value int;"
        expected, = run(setup + ".r2unity-c*;icj")
        first, again = run(setup + "r2unity-A;icj;r2unity-A;icj")
        assert expected == first == again

        # A name may start inside an identifier. An unterminated final name
        # must stop at the table boundary, even with nonzero bytes after it.
        data = metadata()
        strings, size = struct.unpack_from("<II", data, 8 + 2 * 8)
        struct.pack_into("<I", data, 8 + 2 * 8 + 4, size - 1)
        data[strings + size - 1] = ord("!")
        run_index = data.index(b"Run\0", strings) - strings
        missing_index = data.index(b"Missing", strings) - strings
        for first, second, expected in [
            (run_index + 1, missing_index, ["Run", "Missing"]),
            # One past the table and the empty string both require fallbacks.
            (size - 1, 0, ["method.0", "method.1"]),
        ]:
            struct.pack_into("<I", data, methods, first)
            struct.pack_into("<I", data, methods + 36, second)
            path.write_bytes(data)
            classes, = run("r2unity-cj")
            listing = json.loads(subprocess.check_output([str(cli), "-c", "-j", str(path)], timeout=30))
            for result in (classes, listing):
                assert [m["name"] for m in result["classes"][0]["methods"]] == expected
        path.write_bytes(metadata())

        # Two bin objects can share an fd. Loading the first by name loses the second base.
        before, after = run("oba 0 0x77c26cd000;iSj;r2unity-A;iSj",
                            binary=(Path(directory) / "libil2cpp.so").resolve())
        assert next(s["vaddr"] for s in before if s["name"] == ".text") == 0x77c26ce000
        assert before == after, "r2unity-L changed the selected bin object"

        # Exercise RELA, then a downward slide with absolute pointers on disk.
        for original, base in [(0, 0x77c26cd000), (0x400000, 0x10000)]:
            (Path(directory) / "libil2cpp.so").write_bytes(library(original))
            classes, symbols, bins, code, comments, flags = run(
                f"r2unity-cj;e r2unity.code_registration={base + 0x4000:#x};"
                f"e r2unity.metadata_registration={original + 0x4080:#x};"
                "r2unity-sj;r2unity-AA;obj;pdj 1 @ sym.unity.Demo.Run_0;CCj;fj", base)
            assert classes["has_ptrs"] and classes["native_source"] == "heuristic"
            assert classes["code_gen_modules"] == base + 0x4020
            assert classes["code_registration"] == 0
            assert symbols["native_source"] == "override"
            assert symbols["code_registration"] == base + 0x4000
            assert symbols["metadata_registration"] == base + 0x4080
            assert symbols["method_pointers"] == base + 0x4020
            for listing in (classes["classes"][0], symbols):
                assert [m["addr"] for m in listing["methods"]] == [base + 0x1020, 0]
            assert len(bins) == 1 and bins[0]["addr"] == base
            assert code[0]["addr"] == base + 0x1020 and code[0]["bytes"] == "c0035fd6"
            assert any(c["offset"] == base + 0x1020 and "Demo.Run" in c["name"]
                       for c in comments)
            addresses = {flag["name"]: flag["addr"] for flag in flags}
            assert addresses["r2unity.table.reversePInvokeWrappers"] == base + 0x4100
            assert addresses["sym.r2unity.reversePInvokeWrappers.0"] == base + 0x1020

            path.write_bytes(metadata(callbacks=True))
            unresolved, resolved, comments = run(
                f"r2unity-Rj;e r2unity.code_registration={base + 0x4000:#x};"
                "r2unity-Rj;r2unity-AA;CCj", base)
            assert all("wrapper_va" not in m for m in unresolved["reverse_pinvokes"])
            by_method = {m["method"]: m for m in resolved["reverse_pinvokes"]}
            assert set(by_method) == {"Demo.Run", "Demo.Missing"}
            assert by_method["Demo.Run"]["attribute"] == "MonoPInvokeCallback"
            assert by_method["Demo.Run"]["wrapper_va"] == base + 0x1020
            assert by_method["Demo.Run"]["wrapper_index"] == 0
            assert by_method["Demo.Missing"]["attribute"] == "UnmanagedCallersOnly"
            assert "wrapper_va" not in by_method["Demo.Missing"]
            assert any(c["offset"] == base + 0x1020 and "ReversePInvoke Demo.Run" in c["name"]
                       for c in comments)
            path.write_bytes(metadata())


if __name__ == "__main__":
    main()
