"""PlatformIO pre-build step: the menu image the firmware carries (menu/sc64menu.n64).

The Link installs this image on the cartridge when the console's menu is older, so the
firmware and the menu it needs travel together. The image is built from the menu fork
(https://github.com/hudsonbrendon/N64FlashcartMenu, branch feat/ra-link, GPL-3.0) and
published there as a release; it is fetched here instead of being kept in this repository.
A menu/sc64menu.n64 already in place with the right revision next to it is used as it is,
which is how a menu built locally gets in (echo N > menu/.revision).
"""
import os
import urllib.request
import zlib

Import("env")  # noqa: F821  (provided by PlatformIO)

REVISION = 6
DIR = os.path.join(env.subst("$PROJECT_DIR"), "menu")  # noqa: F821
IMAGE, STAMP = os.path.join(DIR, "sc64menu.n64"), os.path.join(DIR, ".revision")

if not (os.path.exists(IMAGE) and os.path.exists(STAMP) and open(STAMP).read().strip() == str(REVISION)):
    url = f"https://github.com/hudsonbrendon/N64FlashcartMenu/releases/download/link-rev{REVISION}/sc64menu-rev{REVISION}.n64"
    print(f"fetching the menu image, revision {REVISION}")
    data = urllib.request.urlopen(url, timeout=120).read()
    os.makedirs(DIR, exist_ok=True)
    with open(IMAGE, "wb") as out:
        out.write(data)
    with open(STAMP, "w") as out:
        out.write(str(REVISION))

# The image is pulled in by an assembler directive the build does not follow, so its checksum
# goes into the flags: a different image then rebuilds what includes it.
env.Append(CPPDEFINES=[("MENU_EMBEDDED_REVISION", REVISION),  # noqa: F821
                       ("MENU_IMAGE_CRC", "0x%08X" % zlib.crc32(open(IMAGE, "rb").read()))])
