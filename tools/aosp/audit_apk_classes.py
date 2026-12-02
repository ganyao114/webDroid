#!/usr/bin/env python3
"""Report APK class references absent from the foreground runtime classpath."""

import argparse
from collections import defaultdict
from functools import lru_cache
from pathlib import Path
import re
import struct
import subprocess
from zipfile import ZipFile


DEX_ENTRY = re.compile(r"classes(?:[2-9]|[1-9][0-9]+)?\.dex")
FRAMEWORK_PREFIXES = (
    "android/", "com/android/internal/", "com/android/server/", "dalvik/",
    "java/", "javax/", "jdk/", "libcore/", "org/", "sun/",
)
FRAMEWORK_STRING_PREFIXES = tuple(
    spelling.encode() for prefix in FRAMEWORK_PREFIXES for spelling in (prefix, prefix.replace("/", "."))
)
FRAMEWORK_LITERAL = re.compile(rb"(?:[a-zA-Z_$][\w$]*[./])+[A-Z_$][\w$]*")
ANDROID_NS = "http://schemas.android.com/apk/res/android"
# Search order used by PhoneLayoutInflater and its LayoutInflater base class.
VIEW_PREFIXES = ("android.widget.", "android.webkit.", "android.app.", "android.view.")
LAYOUT_DIRECTIVES = {"blink", "include", "merge", "requestFocus", "tag"}
MANIFEST_CLASSES = {
    "application": (
        "name", "appComponentFactory", "backupAgent", "classLoader", "manageSpaceActivity", "zygotePreloadName",
    ),
    "activity": ("name", "parentActivityName"),
    "activity-alias": ("targetActivity", "parentActivityName"),
    "instrumentation": ("name",),
    "provider": ("name",),
    "receiver": ("name",),
    "service": ("name",),
}


def word_table(data, offset):
    count, start = struct.unpack_from("<II", data, offset)
    return struct.iter_unpack("<I", memoryview(data)[start:start + count * 4])


def decode_modified_utf8(data):
    if data.isascii():
        return data.decode("ascii")
    text = data.replace(b"\xc0\x80", b"\0").decode("utf-8", "surrogatepass")
    return text.encode("utf-16-le", "surrogatepass").decode("utf-16-le", "surrogatepass")


def read_dex(data, *, scan_literals=False):
    if not data.startswith(b"dex\n"):
        raise ValueError("Expected a standard DEX file")
    strings = [value for (value,) in word_table(data, 0x38)]

    def string_bytes(index):
        offset = strings[index]
        while data[offset] & 0x80:
            offset += 1
        return data[offset + 1:data.index(b"\0", offset + 1)]

    @lru_cache(maxsize=None)
    def descriptor(index):
        return decode_modified_utf8(string_bytes(index))

    types = [descriptor(index) for (index,) in word_table(data, 0x40)]
    count, offset = struct.unpack_from("<II", data, 0x60)
    definitions = {types[struct.unpack_from("<I", data, offset + i * 32)[0]] for i in range(count)}
    literals = set()
    if scan_literals:
        for i in range(len(strings)):
            name = string_bytes(i).lstrip(b"[")
            if name.startswith(b"L") and name.endswith(b";"):
                name = name[1:-1]
            if name.startswith(FRAMEWORK_STRING_PREFIXES) and FRAMEWORK_LITERAL.fullmatch(name):
                literals.add("L" + name.decode().replace(".", "/") + ";")
    refs = {name.lstrip("[") for name in types}
    # A type descriptor present in this DEX is already tracked as a type_ids reference.
    return definitions, refs, literals - refs


def dex_entries(archive):
    for info in archive.infolist():
        if DEX_ENTRY.fullmatch(info.filename):
            yield info.filename, archive.read(info)


def framework_entries(path):
    with path.open("rb") as stream:
        if stream.read(4) == b"dex\n":
            stream.seek(0)
            yield path.name, stream.read()
            return
    with ZipFile(path) as archive:
        yield from dex_entries(archive)


def chunks(data, start, end):
    while start < end:
        kind, header, size = struct.unpack_from("<HHI", data, start)
        if header < 8 or size < header or start + size > end:
            raise ValueError("Invalid Android binary XML chunk")
        yield kind, start, start + header
        start += size


def string_pool(data, start, offsets):
    count, _, flags, strings, _ = struct.unpack_from("<IIIII", data, start + 8)
    utf8 = bool(flags & 0x100)

    def read_length(pos, width):
        value = int.from_bytes(data[pos:pos + width], "little")
        pos += width
        continuation = 1 << (width * 8 - 1)
        if value & continuation:
            value = ((value ^ continuation) << (width * 8)) | int.from_bytes(data[pos:pos + width], "little")
            pos += width
        return value, pos

    result = []
    for i in range(count):
        offset, = struct.unpack_from("<I", data, offsets + 4 * i)
        length, pos = read_length(start + strings + offset, 1 if utf8 else 2)
        if utf8:
            length, pos = read_length(pos, 1)
            result.append(decode_modified_utf8(data[pos:pos + length]))
        else:
            result.append(data[pos:pos + length * 2].decode("utf-16-le", "surrogatepass"))
    return result


def xml_elements(data):
    kind, header, end = struct.unpack_from("<HHI", data)
    if kind != 0x0003 or end != len(data):
        raise ValueError("Expected compiled Android XML")
    strings = []

    def string(index):
        return strings[index] if index != 0xffffffff else ""

    for kind, start, body in chunks(data, header, end):
        if kind == 0x0001:
            strings = string_pool(data, start, body)
        elif kind == 0x0102:
            _, name, first, stride, count = struct.unpack_from("<IIHHH", data, body)
            attributes = {}
            for i in range(count):
                offset = body + first + i * stride
                ns, key, raw, _, _, value_type, value = struct.unpack_from("<IIIHBBI", data, offset)
                if value_type == 0x03 or raw != 0xffffffff:
                    attributes[(string(ns), string(key))] = string(value if raw == 0xffffffff else raw)
            yield string(name), attributes


def component_name(name, package):
    if name.startswith("."):
        name = package + name
    elif "." not in name:
        name = package + "." + name
    return "L" + name.replace(".", "/") + ";"


def manifest_references(data):
    package = ""
    refs = set()
    for name, attributes in xml_elements(data):
        if name == "manifest":
            package = attributes[("", "package")]
        for key in MANIFEST_CLASSES.get(name, ()):
            if value := attributes.get((ANDROID_NS, key)):
                refs.add((component_name(value, package), f"{name}/android:{key}"))
    return package, refs


def layout_references(data, package):
    for name, attributes in xml_elements(data):
        if name in LAYOUT_DIRECTIVES:
            continue
        if name in {"view", "fragment", "androidx.fragment.app.FragmentContainerView"}:
            class_name = attributes.get(("", "class")) or attributes.get((ANDROID_NS, "name"))
            if class_name:
                yield (component_name(class_name, package),)
            if name in {"view", "fragment"}:
                continue
        if "." in name:
            yield (component_name(name, package),)
        elif name[0].isupper():
            yield tuple(component_name(prefix + name, package) for prefix in VIEW_PREFIXES)


def layout_files(aapt2, apk):
    # Resource optimization can rewrite res/layout/... to opaque archive paths.
    result = subprocess.run([aapt2, "dump", "resources", apk], check=True, capture_output=True, text=True)
    layout = False
    for line in result.stdout.splitlines():
        if line.startswith("  type "):
            layout = line.startswith("  type layout ")
        elif layout and (match := re.match(r'\s+\([^)]*\)\s+"([^"]+\.xml)"(?:\s|$)', line)):
            yield match[1]


def is_framework(descriptor):
    return descriptor.startswith("L") and descriptor.endswith(";") and descriptor[1:].startswith(FRAMEWORK_PREFIXES)


def apk_references(apk_path, aapt2):
    references = defaultdict(set)
    definitions = set()
    with ZipFile(apk_path) as apk:
        for path, data in dex_entries(apk):
            classes, types, literals = read_dex(data, scan_literals=True)
            definitions.update(classes)
            for name in filter(is_framework, types):
                references[(name,)].add(("type_ids", path))
            for name in literals:
                references[(name,)].add(("reflection string", path))
        package, manifest = manifest_references(apk.read("AndroidManifest.xml"))
        for name, site in manifest:
            references[(name,)].add(("manifest", site))
        layouts = set(layout_files(aapt2, apk_path))
        layouts.update(name for name in apk.namelist() if re.fullmatch(r"res/layout[^/]*/[^/]+\.xml", name))
        for path in layouts:
            for names in layout_references(apk.read(path), package):
                references[names].add(("layout", path))
    return references, definitions, len(layouts)


def missing_runtime_classes(args, names):
    result = subprocess.run(
        [args.host_probe, "--missing-classes", args.framework, args.fallback],
        input="".join(name + "\n" for name in sorted(names)),
        text=True, capture_output=True, check=True,
    )
    return set(result.stdout.splitlines())


def sdk_classes(path):
    with ZipFile(path) as jar:
        return {"L" + name.removesuffix(".class") + ";" for name in jar.namelist()
                if name.endswith(".class")}


def print_coverage(uncovered, sdk):
    type_ids = set()
    layouts = set()
    for names, sites in uncovered:
        sources = {source for source, _ in sites}
        if "type_ids" in sources and not names[0].startswith("Ldalvik/annotation/"):
            type_ids.add(names[0])
        if sdk is not None and "layout" in sources:
            layouts.update(name for name in names if name.startswith("Landroid/") and name in sdk)
    print(f"Missing APK type_ids (excluding dalvik annotations): {len(type_ids)}")
    if sdk is not None:
        print(f"Missing public SDK type_ids: {len(type_ids & sdk)}")
        print(f"Missing standard Android layout classes: {len(layouts)}"
              + (f" ({', '.join(sorted(layouts))})" if layouts else ""))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk", type=Path, nargs="+")
    parser.add_argument("--aapt2", type=Path, required=True, help="Android SDK aapt2 executable")
    parser.add_argument("--host-probe", type=Path, required=True, help="Host test_aosp17_ui_framework executable")
    parser.add_argument("--framework", type=Path, required=True, help="Upstream framework DEX archive")
    parser.add_argument("--fallback", type=Path, required=True, help="Fallback framework DEX")
    parser.add_argument("--android-jar", type=Path, help="SDK API JAR for public types and layout classes")
    parser.add_argument("--summary", action="store_true", help="omit individual unresolved reference sites")
    args = parser.parse_args()
    sdk = sdk_classes(args.android_jar) if args.android_jar else None

    framework_refs = defaultdict(set)
    for path in (args.framework, args.fallback):
        for dex, data in framework_entries(path):
            _, refs, _ = read_dex(data)
            for name in filter(is_framework, refs):
                framework_refs[(name,)].add(("framework type_ids", f"{path.name}!{dex}"))
    for apk in args.apk:
        refs, definitions, layouts = apk_references(apk, args.aapt2)
        for names, sources in framework_refs.items():
            refs[names].update(sources)
        missing = missing_runtime_classes(args, {name for names in refs for name in names} - definitions)
        uncovered = [(names, sites) for names, sites in refs.items() if all(name in missing for name in names)]
        print(f"{apk.name}\t{len(definitions)} APK DEX classes\t{layouts} layouts"
              f"\t{len(uncovered)} unresolved class names and inflater candidates")
        if args.summary or sdk is not None:
            print_coverage(uncovered, sdk)
        if args.summary:
            continue
        print("class (or inflater candidates)\tsource\tcount\texample")
        for names, sites in sorted(uncovered, key=lambda row: (-len(row[1]), row[0])):
            by_source = defaultdict(list)
            for source, path in sites:
                by_source[source].append(path)
            for source, paths in sorted(by_source.items()):
                print(f"{' | '.join(names)}\t{source}\t{len(paths)}\t{min(paths)}")


if __name__ == "__main__":
    main()
