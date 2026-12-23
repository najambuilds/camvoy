"""Builds the Microsoft Store package (.msix) for Camvoy.

Usage:  python build_msix.py                 (asks for the 3 values from Partner Center)
        python build_msix.py --name N --publisher "CN=..." --publisher-name "Najam Ul Saqib" [--version 2.1.0.0]

The 3 values are on Partner Center -> your app -> Product management -> Product identity:
  Package/Identity/Name, Package/Identity/Publisher, Package/Properties/PublisherDisplayName.
The .msix is not signed: the Microsoft Store signs it for you when you submit it.
Only the Python standard library is used, so it runs on Windows, macOS or Linux.
"""
import argparse
import base64
import hashlib
import re
import struct
import sys
import time
import zlib
from pathlib import Path
from xml.sax.saxutils import escape

HERE = Path(__file__).resolve().parent
LAYOUT = HERE / "package"
BLOCK = 65536
FOOTPRINT = {"appxmanifest.xml", "appxblockmap.xml", "[content_types].xml", "appxsignature.p7x"}

# content type and whether to compress, by extension (same table as Microsoft's packaging tool)
TYPES = {
    "exe": ("application/x-msdownload", True), "dll": ("application/x-msdownload", True),
    "pyd": ("application/octet-stream", True), "py": ("application/octet-stream", True),
    "txt": ("text/plain", True), "xml": ("text/xml", True), "html": ("text/html", True),
    "htm": ("text/html", True), "css": ("text/css", True), "js": ("application/x-javascript", True),
    "json": ("application/json", True), "svg": ("image/svg+xml", True), "ico": ("image/vnd.microsoft.icon", True),
    "png": ("image/png", False), "jpg": ("image/jpeg", False), "jpeg": ("image/jpeg", False),
    "gif": ("image/gif", False), "zip": ("application/x-zip-compressed", False), "gz": ("application/x-gzip-compressed", False),
    "bmp": ("image/bmp", True), "wav": ("audio/wav", True), "csv": ("text/csv", True), "pdf": ("application/pdf", True),
}
MANIFEST_TYPE = "application/vnd.ms-appx.manifest+xml"
BLOCKMAP_TYPE = "application/vnd.ms-appx.blockmap+xml"
ENCODE = {c: "%{:02X}".format(ord(c)) for c in " !#$%&'()+,;=@[]^`{}"}


def opc_name(name):
    out = []
    for ch in name:
        if ch in ENCODE:
            out.append(ENCODE[ch])
        elif ord(ch) > 0x7E:
            out.extend("%{:02X}".format(b) for b in ch.encode("utf-8"))
        else:
            out.append(ch)
    return "".join(out)


def dos_time():
    t = time.localtime()
    return ((t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2),
            ((t.tm_year - 1980) << 9) | (t.tm_mon << 5) | t.tm_mday)


class Writer:
    def __init__(self, f):
        self.f, self.cd, self.count = f, [], 0
        self.tm, self.dt = dos_time()
        self.blockmap = []
        self.defaults, self.overrides = {}, []

    def content_type(self, name, ctype):
        ext = name.rsplit("/", 1)[-1]
        ext = ext.rsplit(".", 1)[1] if "." in ext else ""
        if not ext:
            self.overrides.append(("/" + opc_name(name), ctype))
            return
        known = self.defaults.get(ext.lower())
        if known is None:
            self.defaults[ext.lower()] = (ext, ctype)
        elif known[1] != ctype:
            self.overrides.append(("/" + opc_name(name), ctype))

    def add(self, name, data, compress, ctype=None, in_blockmap=True, encode=True):
        zname = (opc_name(name) if encode else name).encode("utf-8")
        offset = self.f.tell()
        method = 8 if compress else 0
        lfh = struct.pack("<IHHHHHIIIHH", 0x04034B50, 45, 0x08, method, self.tm, self.dt, 0, 0, 0, len(zname), 0) + zname
        self.f.write(lfh)
        if ctype:
            self.content_type(name, ctype)
        blocks, crc, csize = [], 0, 0
        comp = zlib.compressobj(9, zlib.DEFLATED, -15, 9) if compress else None
        for i in range(0, len(data), BLOCK):
            chunk = data[i:i + BLOCK]
            crc = zlib.crc32(chunk, crc)
            out = comp.compress(chunk) + comp.flush(zlib.Z_FULL_FLUSH) if compress else chunk
            self.f.write(out)
            csize += len(out)
            blocks.append((base64.b64encode(hashlib.sha256(chunk).digest()).decode(), len(out)))
        if compress:
            tail = comp.flush(zlib.Z_FINISH)
            self.f.write(tail)
            csize += len(tail)
        self.f.write(struct.pack("<IIQQ", 0x08074B50, crc, csize, len(data)))
        if in_blockmap:
            self.blockmap.append((name.replace("/", "\\"), len(data), len(lfh), blocks, compress))
        self.cd.append(struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 45, 45, 0x08, method, self.tm, self.dt,
                                   crc, csize, len(data), len(zname), 0, 0, 0, 0, 0, offset) + zname)

    def blockmap_xml(self):
        parts = ['<?xml version="1.0" encoding="UTF-8" standalone="no"?>\r\n',
                 '<BlockMap xmlns="http://schemas.microsoft.com/appx/2010/blockmap" '
                 'HashMethod="http://www.w3.org/2001/04/xmlenc#sha256">']
        for name, size, lfh, blocks, compressed in self.blockmap:
            parts.append(f'<File Name="{escape(name, {chr(34): "&quot;"})}" Size="{size}" LfhSize="{lfh}">')
            for h, s in blocks:
                parts.append(f'<Block Hash="{h}" Size="{s}"/>' if compressed else f'<Block Hash="{h}"/>')
            parts.append("</File>")
        parts.append("</BlockMap>")
        return "".join(parts).encode("utf-8")

    def types_xml(self):
        parts = ['<?xml version="1.0" encoding="UTF-8" standalone="yes"?>\r\n',
                 '<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">']
        for ext, ctype in self.defaults.values():
            parts.append(f'<Default Extension="{escape(ext)}" ContentType="{ctype}"/>')
        for part, ctype in self.overrides:
            parts.append(f'<Override PartName="{escape(part)}" ContentType="{ctype}"/>')
        parts.append("</Types>")
        return "".join(parts).encode("utf-8")

    def close(self):
        start = self.f.tell()
        for c in self.cd:
            self.f.write(c)
        size = self.f.tell() - start
        z64 = self.f.tell()
        n = len(self.cd)
        self.f.write(struct.pack("<IQHHIIQQQQ", 0x06064B50, 44, 45, 45, 0, 0, n, n, size, start))
        self.f.write(struct.pack("<IIQI", 0x07064B50, 0, z64, 1))
        self.f.write(struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 0xFFFF, 0xFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0))


def payload_files():
    for p in sorted(LAYOUT.rglob("*")):
        if not p.is_file():
            continue
        rel = p.relative_to(LAYOUT).as_posix()
        if rel.lower() in FOOTPRINT or "__pycache__" in p.parts or p.suffix == ".pyc":
            continue
        if any(part.endswith(".data") for part in p.parts):
            continue
        yield rel, p


def set_identity(xml, name, publisher, pubname, version):
    def sub_attr(text, tag, attr, value):
        pat = re.compile(r'(<%s\b[^>]*?\b%s=")[^"]*(")' % (tag, attr), re.S)
        new, n = pat.subn(lambda m: m.group(1) + escape(value, {'"': "&quot;"}) + m.group(2), text, count=1)
        if n != 1:
            sys.exit(f"Could not find {tag} {attr} in AppxManifest.xml")
        return new
    if name:
        xml = sub_attr(xml, "Identity", "Name", name)
    if publisher:
        xml = sub_attr(xml, "Identity", "Publisher", publisher)
    if version:
        xml = sub_attr(xml, "Identity", "Version", version)
    if pubname:
        xml = re.sub(r"<PublisherDisplayName>.*?</PublisherDisplayName>",
                     lambda m: "<PublisherDisplayName>" + escape(pubname) + "</PublisherDisplayName>", xml, count=1, flags=re.S)
    return xml


def current(xml, attr):
    m = re.search(r'<Identity\b[^>]*?\b%s="([^"]*)"' % attr, xml, re.S)
    return m.group(1) if m else ""


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--name"); ap.add_argument("--publisher"); ap.add_argument("--publisher-name")
    ap.add_argument("--display-name", help="the app name you reserved, if it is not Camvoy")
    ap.add_argument("--version"); ap.add_argument("--out"); ap.add_argument("--yes", action="store_true",
                                                                             help="don't ask, keep current values")
    a = ap.parse_args()
    mpath = LAYOUT / "AppxManifest.xml"
    xml = mpath.read_text(encoding="utf-8")
    m = re.search(r"<PublisherDisplayName>(.*?)</PublisherDisplayName>", xml, re.S)
    cur = {"name": current(xml, "Name"), "publisher": current(xml, "Publisher"),
           "pubname": m.group(1) if m else "", "version": current(xml, "Version")}
    if not a.yes and not (a.name or a.publisher or a.publisher_name):
        print("Copy these from Partner Center -> your app -> Product management -> Product identity.")
        print("Press Enter to keep the value in [brackets].\n")
        a.name = input(f"Package/Identity/Name [{cur['name']}]: ").strip() or None
        a.publisher = input(f"Package/Identity/Publisher [{cur['publisher']}]: ").strip() or None
        a.publisher_name = input(f"Package/Properties/PublisherDisplayName [{cur['pubname']}]: ").strip() or None
        a.display_name = input("Name you reserved in the Store [Camvoy]: ").strip() or None
        a.version = input(f"Version [{cur['version']}]: ").strip() or None
    if a.publisher and not a.publisher.upper().startswith("CN="):
        sys.exit("Publisher must start with CN= (copy it exactly from Partner Center).")
    if a.version and not re.fullmatch(r"\d+\.\d+\.\d+\.0", a.version):
        sys.exit("Version must look like 2.1.0.0 (four numbers, the last one 0).")
    xml = set_identity(xml, a.name, a.publisher, a.publisher_name, a.version)
    if a.display_name:
        n = escape(a.display_name, {'"': "&quot;"})
        xml = re.sub(r"<DisplayName>.*?</DisplayName>", lambda m: f"<DisplayName>{n}</DisplayName>", xml, count=1, flags=re.S)
        xml = re.sub(r'(<uap:VisualElements\b[^>]*?\bDisplayName=")[^"]*', lambda m: m.group(1) + n, xml, count=1, flags=re.S)
    mpath.write_text(xml, encoding="utf-8")
    name, version = current(xml, "Name"), current(xml, "Version")
    out = Path(a.out) if a.out else HERE / f"{name.split('.')[-1]}_{version}_x64.msix"

    count, total = 0, 0
    with open(out, "wb") as f:
        w = Writer(f)
        for rel, p in payload_files():
            data = p.read_bytes()
            ext = p.suffix[1:].lower()
            ctype, comp = TYPES.get(ext, ("application/octet-stream", True))
            w.add(rel, data, comp, ctype)
            count += 1
            total += len(data)
        w.add("AppxManifest.xml", xml.encode("utf-8"), True, MANIFEST_TYPE)
        bm = w.blockmap_xml()
        w.add("AppxBlockMap.xml", bm, True, BLOCKMAP_TYPE, in_blockmap=False)
        w.add("[Content_Types].xml", w.types_xml(), True, None, in_blockmap=False, encode=False)
        w.close()
    print(f"\nDone: {out.name}  ({count} files, {total / 1e6:.1f} MB unpacked, {out.stat().st_size / 1e6:.1f} MB package)")
    print(f"Identity: {name}  |  {current(xml, 'Publisher')}  |  version {version}")
    return out


if __name__ == "__main__":
    main()
