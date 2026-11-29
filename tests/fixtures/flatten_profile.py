#!/usr/bin/env python3
"""Flatten a vendor-profile ini section chain into a standalone CLI-loadable config.

Usage: flatten_profile.py <Snapmaker.ini> <section-name> <out.ini> [more key=value ...]
Resolves `inherits` chains within the same file, preserving multi-line values.
"""
import sys, re

def parse_sections(path):
    sections = {}   # name -> dict(key -> [lines])
    order = []
    cur = None
    with open(path, encoding="utf-8") as fh:
        for raw in fh:
            line = raw.rstrip("\n").rstrip("\r")
            m = re.match(r"^\[(.+)\]\s*$", line)
            if m:
                cur = m.group(1)
                sections.setdefault(cur, {})
                if cur not in order:
                    order.append(cur)
                continue
            if cur is None or not line.strip() or line.lstrip().startswith("#"):
                continue
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            sections[cur].setdefault(k.strip(), []).append(v)
    return sections

def flatten(sections, name, seen=None):
    seen = seen or set()
    if name in seen:
        raise RuntimeError(f"inherit cycle at {name}")
    seen.add(name)
    if name not in sections:
        raise RuntimeError(f"missing section [{name}]")
    out = {}
    inherits = sections[name].get("inherits", [""])
    inh = inherits[0].strip() if inherits else ""
    if inh:
        prefix = name.split(":", 1)[0] + ":"
        for part in inh.split(";"):
            part = part.strip()
            if part:
                out.update(flatten(sections, prefix + part if ":" not in part else part, seen))
    out.update(sections[name])
    out.pop("inherits", None)
    return out

def main():
    ini_path, section, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
    extra = sys.argv[4:]
    sections = parse_sections(ini_path)
    flat = flatten(sections, section)
    for kv in extra:
        k, v = kv.split("=", 1)
        flat[k.strip()] = [v]
    with open(out_path, "w", encoding="utf-8") as fh:
        for k in sorted(flat):
            for v in flat[k]:
                fh.write(f"{k} = {v.rstrip()}\n")
    print(f"wrote {out_path}: {len(flat)} keys from [{section}]")

if __name__ == "__main__":
    main()
