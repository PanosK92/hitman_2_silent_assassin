"""Package runtime prerequisites only. Never read the build's original/ directory."""
from pathlib import Path
import sys
from zipfile import ZIP_DEFLATED, ZipFile


def linux(inputs, build, sdk, fonts):
    """Linux brings its own Python and has SDL inside the program, so only the emulator and the notices travel."""
    payload = build / "preparation.zip"
    with ZipFile(payload, "w", ZIP_DEFLATED) as target:
        with ZipFile(inputs / "unicorn-linux.whl") as unicorn:
            for name in unicorn.namelist():
                if name.startswith("unicorn/") and (name.endswith(".py") or ".so" in name):
                    target.writestr(name, unicorn.read(name))
        target.write(Path(__file__).resolve().parent / "prepare.py", "tools/prepare.py")
    resources = {202: sdk / "LICENSE.txt", 203: payload, 204: inputs / "unicorn-license.txt", 205: inputs / "unicorn-2.1.4.tar.gz",
                 301: fonts / "Barlow-SemiBold.ttf", 302: fonts / "Barlow-Bold.ttf", 303: fonts / "OFL.txt"}
    (build / "standalone.rc").write_text("".join(f'{i} RCDATA "{path.as_posix()}"\n' for i, path in resources.items()), encoding="utf-8")


def main(inputs, build, sdl, sdk, steam_check):
    tools = Path(__file__).resolve().parent
    payload = build / "preparation.zip"
    with ZipFile(payload, "w", ZIP_DEFLATED) as target:
        with ZipFile(inputs / "python.zip") as python:
            for name in python.namelist():
                if name not in ("pythonw.exe", "python.cat"):
                    target.writestr(name, python.read(name))
        with ZipFile(inputs / "unicorn.whl") as unicorn:
            for name in unicorn.namelist():
                if name.startswith("unicorn/") and name.endswith((".py", ".dll")):
                    target.writestr(name, unicorn.read(name))
        target.write(tools / "prepare.py", "tools/prepare.py")
        target.write(steam_check, "tools/steam_ownership.exe")

    # Keep the component's unmodified license and matching source accessible
    # separately from the transient Python installation.
    resources = [sdl, sdk / "LICENSE.txt", payload, inputs / "unicorn-license.txt",
                 inputs / "unicorn-2.1.4.tar.gz"]
    with ZipFile(inputs / "python.zip") as python:
        (build / "python-license.txt").write_bytes(python.read("LICENSE.txt"))
    resources.append(build / "python-license.txt")
    lines = [f'{i} RCDATA "{path.as_posix()}"' for i, path in enumerate(resources, 201)]
    (build / "standalone.rc").write_text('#pragma code_page(65001)\n' + '\n'.join(lines) + '\n', encoding="utf-8")


if __name__ == "__main__":
    if sys.argv[1] == "--linux":
        linux(*map(Path, sys.argv[2:]))
    else:
        main(*map(Path, sys.argv[1:]))
