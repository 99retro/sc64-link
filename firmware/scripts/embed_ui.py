"""PlatformIO pre-build step: pack web/index.html (the whole web interface) into src/ui.h.

The page is stored gzipped, which is also how it is served, so it costs about a quarter of
its size in flash and on the air. The logo comes from ../brand and is inlined where the
page says <!--LOGO--> and data:LOGO. Its texts are web/lang/<language>.json, one file per
language with the same keys (English is the reference), inlined where the page says
/*LANG*/{}/*LANG*/ in the order of LANGUAGES below.
"""
import base64
import gzip
import json
import os

LANGUAGES = ["en", "pt", "es", "fr", "de", "it", "ja", "zh"]


def languages(web):
    """The texts as one JavaScript object, checked against English: same keys, same %s."""
    texts = {code: json.load(open(os.path.join(web, "lang", code + ".json"), encoding="utf-8")) for code in LANGUAGES}

    def same(reference, other, where):
        assert type(reference) is type(other), where
        if isinstance(reference, dict):
            assert reference.keys() == other.keys(), (where, set(reference) ^ set(other))
            for key in reference:
                same(reference[key], other[key], where + "." + key)
        elif isinstance(reference, list):
            assert len(reference) == len(other), where
        else:
            assert reference.count("%s") == other.count("%s"), where

    for code in LANGUAGES[1:]:
        same(texts["en"], texts[code], code)
    return json.dumps(texts, ensure_ascii=False, separators=(",", ":"))

Import("env")  # noqa: F821  (provided by PlatformIO)

ROOT = env.subst("$PROJECT_DIR")  # noqa: F821
page = open(os.path.join(ROOT, "web", "index.html"), encoding="utf-8").read()
page = page.replace("/*LANG*/{}/*LANG*/", languages(os.path.join(ROOT, "web")))
logo = open(os.path.join(ROOT, "..", "brand", "logo.svg"), encoding="utf-8").read()
icon = open(os.path.join(ROOT, "..", "brand", "icon.svg"), encoding="utf-8").read()
page = page.replace("<!--LOGO-->", logo[logo.index("<svg"):]).replace(
    "data:ICON", "data:image/svg+xml;base64," + base64.b64encode(icon.encode()).decode())
packed = gzip.compress(page.encode("utf-8"), 9, mtime=0)
lines = [", ".join(str(b) for b in packed[i:i + 24]) for i in range(0, len(packed), 24)]
with open(os.path.join(ROOT, "src", "ui.h"), "w") as out:
    out.write("// Generated from web/index.html by scripts/embed_ui.py: the web interface, gzipped. Do not edit.\n"
              "#pragma once\n#include <Arduino.h>\n\n"
              f"static const uint32_t UI_SIZE = {len(packed)};\n"
              "static const uint8_t UI[] PROGMEM = {\n    " + ",\n    ".join(lines) + "\n};\n")
print(f"web interface: {len(page)} bytes, {len(packed)} gzipped")
