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
    ".local/SDL3-3.4.18/lib/x64/SDL3.dll": "448187e3f3b3d8ed37481e19c2bd7b99fc7011e75069e45a35f6528a1f3e2e89",
    ".local/uncensored/files_1.01/streams.wav": "e139a5e66164edb845f098c0d3d2a63b8b194fefbe5d03ec3b334c9375f9f4d1",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1_Briefing.WHD": "f068688f00660d4b041cfebd02f6b4337465349c637c2fd016e4cbf52ba7c84d",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1_Briefing.ZIP": "ae17aa61faa5851c44d83f9dbb9e331bc071261caf8e1e019c4de7c88284ddc4",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1__LOAD.ZIP": "ecd259f18e9aeb3972a6b94bfbc9990ceef95f0b664904ceeaf77753078d176b",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1__MAIN.WAV": "4d0073b04efc5fa6ec2b648850b19de6ab2f53fe38b6eb02947a1e6e25639cc6",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1__MAIN.WHD": "7252b3b64bb08137095b60c510fda3739f853bac4e37798ebeac956cd55f18ec",
    ".local/uncensored/files_1.01/Scenes/C6-1/C6-1__MAIN.ZIP": "d0a58c5123dd088d5c5145f8a61d8d70f299668bcddad7b3f8599c1acccc9919",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2_Briefing.WHD": "bced23ac75a1265062482eb63325bdf4b420357f6a3b179085e55aebe8770fcd",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2_Briefing.ZIP": "50ffcf34f0ef1968fc825ff46d3849a63d3a4ae7a52ff80f6927abc4087d10f8",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2_CUT_CultLeader.ZIP": "28318df2d3466f0ea7ed58ef3dec3c7d6a048b6b998785bf37259eef0f850e0b",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2__LOAD.ZIP": "c342ea7d3b3acdee7dca70e93e6868a2eb44a6df0180bda830f0b231a8c6b39d",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2__MAIN.WHD": "683044e4183066ef4f9265d65c1ddd1bea30522e0c8e9f6eeb4d95046a5edf13",
    ".local/uncensored/files_1.01/Scenes/C6-2/C6-2__MAIN.ZIP": "cfb7697e529622bd06eb4d2b90ab313f582a64c73918d2db8331a95c86b0a8a9",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3_Briefing.WHD": "6efe788c7c232d2fb0f34890cd05da037375b1937c8d1f1a887aace47dd3e3b6",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3_Briefing.ZIP": "f59623d46533c91d7566a3b491048d7c2e86fa0bf321aaa54d7f667553d4a1c9",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3_CUT_UNFindsNuke.WHD": "d9a250616c4c9ec19f6e03fd89f06976f2c03b86f1328be2280a78d967be8be3",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3_CUT_UNFindsNuke.ZIP": "9f2cf4dcf88182be327c94ad1876c635195cfe8bf966a97c3db8c8d6d69b724a",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3__LOAD.ZIP": "1296b0c74468fc6cd1eccc0995cc7d13c343dcd349d94e06585035ac3d59151a",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3__MAIN.WHD": "912cb10d808f66dd97083dc75598df1922a8c69c3093b6e75d574889b2ab496d",
    ".local/uncensored/files_1.01/Scenes/C6-3/C6-3__MAIN.ZIP": "4ae5030bc3f2ea81b07f84d0f531069d788cdba0777f38a6955068c65c60c522",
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
