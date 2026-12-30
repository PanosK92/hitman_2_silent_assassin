"""Build the private, deterministic Actions input archive from a prepared checkout."""
from hashlib import sha256
from pathlib import Path
from zipfile import ZipFile, ZipInfo


ROOT = Path(__file__).resolve().parents[1]
SDK = ROOT / ".local/SDL3-3.4.18"
INPUTS = {
    "original/hitman2_unpacked.exe": "5c3d6d8e0b331d4a7378466f636796a60d637cec55e2358fb74b97a03ca6355d",
    "original/RenderD3D.dll": "e9aff44931aa6c361fdcc49d1f5969d19777923c8f6c2c2e18e439bfd53c871d",
    "original/jpegdll.dll": "8f4047c1a47e485161064eb7d3a9275b61b0de9be156d9d613bfc2d03f0ad51f",
    "original/p5dll.dll": "2b4720e74e4d7c61e67f1fc13d44e33b3954e2369236b3d3caa86dc0a4312d0a",
    ".local/SDL3-3.4.18/lib/x64/SDL3.dll": "0b18ac95151824b5569f31429684128b208eb4e1bef72e6e5d20ee7b12ed7847",
}


def main():
    files = {ROOT / name for name in INPUTS}
    files.update(SDK.glob("cmake/*.cmake"))
    files.update(SDK.glob("include/SDL3/*.h"))
    files.update([SDK / "LICENSE.txt", SDK / "lib/x64/SDL3.lib"])
    destination = ROOT / ".local/hm2_build_inputs.zip"
    temp = destination.with_suffix(".partial")
    # Store rather than recompress to get stable bytes across Python/zlib versions.
    with ZipFile(temp, "w") as bundle:
        for path in sorted(files):
            name = path.relative_to(ROOT).as_posix()
            content = path.read_bytes()
            if name in INPUTS and sha256(content).hexdigest() != INPUTS[name]:
                raise SystemExit(f"{name} is not the expected build input")
            entry = ZipInfo(name)
            entry.create_system = 0
            entry.external_attr = 32
            bundle.writestr(entry, content)
    temp.replace(destination)
    print(f"Private build inputs only. Do not publish or commit {destination}")
    print(f"SHA256 {sha256(destination.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    main()
