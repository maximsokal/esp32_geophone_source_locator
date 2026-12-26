"""Import the raw PB2 archive response with ESP code before comparing primary results."""
import json
import shlex
import subprocess
import sys

from bench import BUILD, HERE, OUT


def build():
    commands = subprocess.check_output(["ninja", "-t", "commands", "pb2_archive_tests"],
                                       cwd=BUILD, text=True).splitlines()
    compile_args = next(shlex.split(line) for line in commands if line.endswith("archive_import.c'") or
                        line.endswith("/archive_import.c"))
    includes = [arg for arg in compile_args if arg.startswith("-I")]
    subprocess.run(["gcc", "-std=gnu11", *includes, HERE / "display.c",
                    "components/localization_job/localization_pb2_import.c", BUILD / "libpb2_archive.a",
                    BUILD / "libpb2_shared_math.a", "-lm", "-lstdc++", "-o", OUT / "display"],
                   check=True, cwd=HERE.parents[1])


if __name__ == "__main__":
    build()
    names = sys.argv[1:] or (json.loads((OUT / "cases.json").read_text()) +
                            json.loads((OUT / "timing.json").read_text()))
    for name in names:
        for mode in ("off", "on"):
            path = OUT / name / f"{mode}.json"
            result = subprocess.check_output([OUT / "display"], input=path.read_bytes())
            path.with_suffix(".display.json").write_bytes(result)
            print(name, mode, json.loads(result)["tft"])
