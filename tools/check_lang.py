#!/usr/bin/env python3
"""Check the translations against English: the project page (docs/lang) and the web
interface (firmware/web/lang). Same keys, the same %s placeholders, and for the page the
same markup inside each text (tags and their attributes, in any order).

    tools/check_lang.py            # everything
    tools/check_lang.py docs/lang/es.json
"""
import glob
import json
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")


def compare(reference, other, where, problems):
    if type(reference) is not type(other):
        problems.append(f"{where}: type differs")
    elif isinstance(reference, dict):
        for key in reference:
            if key not in other:
                problems.append(f"{where}.{key}: missing")
            else:
                compare(reference[key], other[key], f"{where}.{key}", problems)
        problems += [f"{where}.{key}: not in English" for key in other if key not in reference]
    elif isinstance(reference, list):
        if len(reference) != len(other):
            problems.append(f"{where}: {len(other)} items, English has {len(reference)}")
        else:
            for i, (a, b) in enumerate(zip(reference, other)):
                compare(a, b, f"{where}[{i}]", problems)
    else:
        if reference.count("%s") != other.count("%s"):
            problems.append(f"{where}: placeholders differ")
        if reference and not other:
            problems.append(f"{where}: empty")
        tags = lambda text: sorted(re.findall(r"<[^>]+>", text))
        if tags(reference) != tags(other):
            problems.append(f"{where}: markup differs: {tags(other)} instead of {tags(reference)}")


files = sys.argv[1:] or sorted(glob.glob(os.path.join(ROOT, "docs", "lang", "*.json")) + glob.glob(os.path.join(ROOT, "firmware", "web", "lang", "*.json")))
bad = False
for path in files:
    if os.path.basename(path) == "en.json":
        continue
    reference = json.load(open(os.path.join(os.path.dirname(path), "en.json"), encoding="utf-8"))
    problems = []
    compare(reference, json.load(open(path, encoding="utf-8")), "", problems)
    print(os.path.relpath(path, ROOT) + ":", "ok" if not problems else "")
    for problem in problems:
        print("  " + problem)
    bad = bad or bool(problems)
sys.exit(1 if bad else 0)
