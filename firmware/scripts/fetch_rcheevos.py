"""PlatformIO pre-build step: fetch rcheevos (the RetroAchievements client library) at a
pinned commit into lib/rcheevos, with a library.json that builds only what the Link uses.

rcheevos is not packaged for PlatformIO and ships sources that do not build here
(libretro glue, the Windows RAIntegration bridge, disc hashing), hence the filter.
"""
import io
import json
import os
import shutil
import urllib.request
import zipfile

Import("env")  # noqa: F821  (provided by PlatformIO)

COMMIT = "eea6461f172d37d36b0d56568f13a505e0a9fd86"
LIB = os.path.join(env.subst("$PROJECT_DIR"), "lib", "rcheevos")  # noqa: F821
STAMP = os.path.join(LIB, ".commit")

if not (os.path.exists(STAMP) and open(STAMP).read().strip() == COMMIT):
    print(f"fetching rcheevos {COMMIT[:7]}")
    data = urllib.request.urlopen(f"https://github.com/RetroAchievements/rcheevos/archive/{COMMIT}.zip", timeout=60).read()
    shutil.rmtree(LIB, ignore_errors=True)
    with zipfile.ZipFile(io.BytesIO(data)) as archive:
        root = archive.namelist()[0]
        for name in archive.namelist():
            relative = name[len(root):]
            if relative.startswith(("src/", "include/", "LICENSE")) and not name.endswith("/"):
                target = os.path.join(LIB, relative)
                os.makedirs(os.path.dirname(target), exist_ok=True)
                with open(target, "wb") as out:
                    out.write(archive.read(name))
    with open(STAMP, "w") as out:
        out.write(COMMIT)

with open(os.path.join(LIB, "library.json"), "w") as out:
    json.dump({
        "name": "rcheevos",
        "version": "0.0.0",
        "build": {
            "srcFilter": ["+<client/*.c>", "-<client/rc_client_raintegration.c>",
                          "+<runtime/*.c>", "+<api/*.c>", "+<util/*.c>"],
            # No Lua, no threads (one task owns the client; it also lets a frame be abandoned
            # from the memory callback, see ra.cpp). On this target uint32_t is "unsigned long",
            # which the library mixes freely with "unsigned int": same size, so allow it.
            "flags": ["-DRC_DISABLE_LUA", "-DRC_NO_THREADS", "-w", "-Wno-error=incompatible-pointer-types"],
        },
    }, out, indent=2)
