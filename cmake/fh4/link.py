#!/usr/bin/env python3
"""Runs in place of lld-link: links once for the LTO object, converts it, links again."""
import glob
import os
import subprocess
import sys
import tempfile

from check import check_image
from convert import CoffObject, TableError, convert, expect

OUTPUT_OPTIONS = ("/out:", "/implib:", "/pdb:")


def option_value(arguments, option):
    return next((a[len(option):] for a in arguments if a.lower().startswith(option)), None)


def is_bitcode(path):
    with open(path, "rb") as file:
        return file.read(4) == b"BC\xc0\xde"


def link(linker, arguments):
    expect(not any(a.startswith("@") for a in arguments), "response files are not read")
    output = option_value(arguments, "/out:")
    expect(output, "the link has no /out:")
    with tempfile.TemporaryDirectory(prefix="xscal-fh4-") as folder:
        first = [a for a in arguments if not a.lower().startswith(OUTPUT_OPTIONS)]
        first += [f"/out:{folder}/first.dll", f"/implib:{folder}/first.lib", f"/pdb:{folder}/first.pdb",
                  "/lldsavetemps"]
        subprocess.run([linker, *first], check=True)
        lto_objects = glob.glob(os.path.join(folder, "*.lto*.obj"))
        expect(len(lto_objects) == 1, "full LTO makes one object, this link made", len(lto_objects))

        coff = CoffObject(lto_objects[0])
        convert(coff)
        converted = os.path.join(folder, "fh4.obj")
        coff.write(converted)

        # weak aliases of ??_G, left undefined in the LTO object
        aliases = [f"/alternatename:{s.name}=??_G{s.name[4:]}" for s in coff.symbols.values()
                   if s.name.startswith("??_E") and s.section == 0]
        second = [a for a in arguments if not (a.lower().endswith(".obj") and
                                               os.path.isfile(a) and is_bitcode(a))]
        subprocess.run([linker, *second, converted, *aliases], check=True)
    try:
        check_image(output)
    except TableError:
        os.remove(output)
        raise


if __name__ == "__main__":
    try:
        link(sys.argv[1], sys.argv[2:])
    except TableError as error:
        sys.exit(f"FH4 conversion failed: {error}\nBuild with XSCAL_FH4=OFF to keep the FH3 tables.")
    except subprocess.CalledProcessError as error:
        sys.exit(error.returncode)
