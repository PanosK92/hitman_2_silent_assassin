"""Pack the Gurdwara restoration files into a resource the executable carries."""
from pathlib import Path
from zipfile import ZIP_DEFLATED, ZipFile
import sys

FILES = [
    "streams.wav",
    "Scenes/C6-1/C6-1_Briefing.WHD", "Scenes/C6-1/C6-1_Briefing.ZIP",
    "Scenes/C6-1/C6-1__LOAD.ZIP",
    "Scenes/C6-1/C6-1__MAIN.WAV", "Scenes/C6-1/C6-1__MAIN.WHD", "Scenes/C6-1/C6-1__MAIN.ZIP",
    "Scenes/C6-2/C6-2_Briefing.WHD", "Scenes/C6-2/C6-2_Briefing.ZIP",
    "Scenes/C6-2/C6-2_CUT_CultLeader.ZIP", "Scenes/C6-2/C6-2__LOAD.ZIP",
    "Scenes/C6-2/C6-2__MAIN.WHD", "Scenes/C6-2/C6-2__MAIN.ZIP",
    "Scenes/C6-3/C6-3_Briefing.WHD", "Scenes/C6-3/C6-3_Briefing.ZIP",
    "Scenes/C6-3/C6-3_CUT_UNFindsNuke.WHD", "Scenes/C6-3/C6-3_CUT_UNFindsNuke.ZIP",
    "Scenes/C6-3/C6-3__LOAD.ZIP",
    "Scenes/C6-3/C6-3__MAIN.WHD", "Scenes/C6-3/C6-3__MAIN.ZIP",
]


def main(source, build):
    source, build = Path(source), Path(build)
    archive = build / "uncensored.zip"
    with ZipFile(archive, "w", ZIP_DEFLATED) as bundle:
        for name in FILES:
            bundle.write(source / name, name)
    (build / "uncensored.rc").write_text(f'8 RCDATA "{archive.as_posix()}"\n', encoding="utf-8")


if __name__ == "__main__":
    main(*sys.argv[1:])
