"""Prepares the developer's own Hitman 2: Silent Assassin install for translation.

Finds the Steam install, copies the game's modules into original/ and unpacks hitman2.exe, which ships compressed with
PECompact. The unpacker inside the executable runs in an emulator (Unicorn), so the game itself is never started. The
unpacker also asks Steam whether the account owns the game; that question goes to the real Steam client, which must be
running, and unpacking stops unless it says yes. The install is only ever read.

Usage: prepare.py [--install <folder>]

Writes original/hitman2_unpacked.exe (the unpacked program as an ordinary PE, for the translator and Ghidra) and
original/hitman2_imports.json (the entry point and every import slot with its DLL and function).
"""
import argparse
import ctypes
import hashlib
import json
import re
import shutil
import os
import struct
import subprocess
import sys
from pathlib import Path

import unicorn
from unicorn import x86_const as ux

STEAM_APP = "6850"
PACKED_SHA256 = "f85765f1b36734165fc22122050ca39ca1b8873f9b2d430b50a8271cde5d5136"
MODULES = ["hitman2.exe", "RenderD3D.dll", "jpegdll.dll", "p5dll.dll", "xmlparse.dll", "eax.dll", "Msvcp60.dll", "msvcrt.dll"]

UNPACKER_EXIT = 0x006eb901  # jmp eax: the unpacker is done and eax holds the original entry point
THUNKS, THUNKS_SIZE = 0x70000000, 0x10000
HEAP, HEAP_SIZE = 0x20000000, 0x4000000
STACK, STACK_SIZE = 0x30000000, 0x100000

# PECompact merged the original sections into one; these are the program's own boundaries (code ends where the import
# address table begins).
SECTIONS = [(b".text", 0x001000, 0x239000, 0x60000020), (b".rdata", 0x239000, 0x278000, 0x40000040),
            (b".data", 0x278000, 0x2dc000, 0xc0000040), (b".rsrc", 0x2dc000, 0x2ec000, 0x40000040)]

SOURCE = Path(__file__).resolve().parent.parent


def linux_steam_folders():
    """Every Steam client of this user: Valve's package, then Debian's, Flatpak and Snap."""
    names = [".steam/steam", ".local/share/Steam", ".steam/debian-installation",
             ".var/app/com.valvesoftware.Steam/.local/share/Steam", "snap/steam/common/.local/share/Steam"]
    return list(dict.fromkeys((Path.home() / name).resolve() for name in names if (Path.home() / name).is_dir()))


def linux_steam_ownership(app):
    """The same answer from the running Linux client, which has no Steam.dll. Its newer BIsSubscribedApp says yes to every
    number when asked from outside a game, so this asks when the account got the game: zero means it does not have it."""
    def method(this, index, result, *arguments):
        table = ctypes.cast(this, ctypes.POINTER(ctypes.POINTER(ctypes.c_void_p)))[0]
        return lambda *values: ctypes.CFUNCTYPE(result, ctypes.c_void_p, *arguments)(table[index])(this, *values)

    for steam in linux_steam_folders():
        library = steam / "linux64/steamclient.so"
        if not library.is_file():
            continue
        create = ctypes.CDLL(str(library)).CreateInterface
        create.restype = ctypes.c_void_p
        create.argtypes = [ctypes.c_char_p, ctypes.c_void_p]
        client = create(b"SteamClient020", None)
        pipe = method(client, 0, ctypes.c_int)() if client else 0
        if not pipe:
            continue
        user = method(client, 2, ctypes.c_int, ctypes.c_int)(pipe)
        apps = user and method(client, 15, ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p)(user, pipe, b"STEAMAPPS_INTERFACE_VERSION008")
        bought = method(apps, 8, ctypes.c_uint32, ctypes.c_uint32)(int(app)) if apps else 0
        if user:
            method(client, 4, None, ctypes.c_int, ctypes.c_int)(pipe, user)
        method(client, 1, ctypes.c_bool, ctypes.c_int)(pipe)
        if not apps:
            continue
        if not bought:
            raise SystemExit("The Steam account that is signed in does not own the game")
        return 1, 1, 1
    raise SystemExit("Steam is not running or nobody is signed in, so ownership of the game cannot be checked")


def steam_folder():
    if sys.platform != "win32":
        return next(iter(linux_steam_folders()), None)
    import winreg
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as key:
            return Path(winreg.QueryValueEx(key, "SteamPath")[0])
    except OSError:
        return None


def steam_ownership(app):
    """What the real Steam client answers: (SteamStartup, SteamIsAppSubscribed, subscribed)."""
    if sys.platform != "win32":
        return linux_steam_ownership(app)
    steam = steam_folder()
    # Proton places Steam's legacy compatibility DLL in its Windows prefix.
    if not steam or not (steam / "Steam.dll").is_file():
        steam = Path(r"C:\Program Files (x86)\Steam")
    if not (steam / "Steam.dll").is_file():
        raise SystemExit("Steam is not installed, so ownership of the game cannot be checked")
    helper = SOURCE / "tools/steam_ownership.exe"
    if helper.is_file():
        command = [str(helper), str(steam.resolve() / "Steam.dll")]
    else:
        # Source builds run preparation before CMake builds the packaged helper.
        shell = Path(os.environ["SystemRoot"]) / "SysWOW64/WindowsPowerShell/v1.0/powershell.exe"
        command = [str(shell), "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(SOURCE / "tools/steam_ownership.ps1"),
                   "-steam", str(steam), "-app", str(app)]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    answer = re.search(r"^(-?\d+) (-?\d+) (-?\d+)\s*$", result.stdout, re.M)
    if result.returncode or not answer or not all(int(value) > 0 for value in answer.groups()):
        raise SystemExit(f"Steam could not be asked about the game: {(result.stderr or result.stdout).strip()}")
    return tuple(int(v) for v in answer.groups())


def steam_install():
    """The folder Steam installed the game in, from its library list and the game's manifest."""
    steam = steam_folder()
    if not steam:
        return None
    libraries = [steam]
    listing = steam / "steamapps" / "libraryfolders.vdf"
    if listing.exists():
        found = re.findall(r'"path"\s+"([^"]+)"', listing.read_text(encoding="utf-8"))
        libraries += [Path(p.replace("\\\\", "\\")) for p in found]
    for library in libraries:
        manifest = library / "steamapps" / f"appmanifest_{STEAM_APP}.acf"
        if not manifest.exists():
            continue
        name = re.search(r'"installdir"\s+"([^"]+)"', manifest.read_text(encoding="utf-8"))
        folder = library / "steamapps" / "common" / name.group(1) if name else None
        if folder and (folder / "hitman2.exe").exists():
            return folder
    return None


def map_image(data):
    """The executable as Windows maps it: headers and sections at their virtual addresses."""
    pe = struct.unpack_from("<I", data, 0x3c)[0]
    sections = struct.unpack_from("<H", data, pe + 6)[0]
    optional = struct.unpack_from("<H", data, pe + 20)[0]
    entry = struct.unpack_from("<I", data, pe + 40)[0]
    base = struct.unpack_from("<I", data, pe + 52)[0]
    size = struct.unpack_from("<I", data, pe + 80)[0]
    headers = struct.unpack_from("<I", data, pe + 84)[0]
    imports = struct.unpack_from("<I", data, pe + 24 + 104)[0]
    image = bytearray(size)
    image[:headers] = data[:headers]
    for i in range(sections):
        address, raw_size, raw = struct.unpack_from("<III", data, pe + 24 + optional + i * 40 + 12)
        image[address:address + raw_size] = data[raw:raw + raw_size]
    return image, base, base + entry, imports


def text_at(image, offset):
    return bytes(image[offset:image.index(0, offset)]).decode("latin-1")


class Unpacker:
    """Runs the packed executable's own unpacker and answers the few Windows calls it makes."""

    ARGUMENTS = {"LoadLibraryA": 1, "GetModuleHandleA": 1, "GetProcAddress": 2, "VirtualAlloc": 4, "VirtualFree": 3, "VirtualProtect": 4,
                 "FreeLibrary": 1, "MessageBoxA": 4, "ExitProcess": 1}
    STEAM = {"SteamStartup": 2, "SteamIsAppSubscribed": 4, "SteamCleanup": 1}  # cdecl: the caller removes the arguments

    def __init__(self, image, base, imports):
        self.base = base
        self.size = len(image)
        self.thunks = []
        self.modules = {}
        self.heap = HEAP
        self.error = None
        self.ownership = None
        while struct.unpack_from("<I", image, imports + 12)[0]:
            lookup, _, _, name, slots = struct.unpack_from("<IIIII", image, imports)
            dll = text_at(image, name)
            entry = lookup or slots
            while True:
                value = struct.unpack_from("<I", image, entry)[0]
                if not value:
                    break
                struct.pack_into("<I", image, slots, self.thunk(dll, text_at(image, value + 2)))
                entry += 4
                slots += 4
            imports += 20
        self.mu = mu = unicorn.Uc(unicorn.UC_ARCH_X86, unicorn.UC_MODE_32)
        mu.mem_map(base, (self.size + 0xfff) & ~0xfff)
        mu.mem_write(base, bytes(image))
        mu.mem_map(THUNKS, THUNKS_SIZE)
        mu.mem_write(THUNKS, b"\xc3" * THUNKS_SIZE)
        mu.mem_map(HEAP, HEAP_SIZE)
        mu.mem_map(STACK, STACK_SIZE)
        mu.reg_write(ux.UC_X86_REG_ESP, STACK + STACK_SIZE - 0x1000)
        mu.hook_add(unicorn.UC_HOOK_CODE, self.windows_call, begin=THUNKS, end=THUNKS + THUNKS_SIZE - 1)

    def thunk(self, dll, name):
        key = (dll, name)
        if key not in self.thunks:
            self.thunks.append(key)
        return THUNKS + 16 * self.thunks.index(key)

    def string(self, address):
        data = bytearray()
        while (ch := self.mu.mem_read(address + len(data), 1)[0]) != 0:
            data.append(ch)
        return data.decode("latin-1")

    def windows_call(self, mu, address, size, user):
        dll, name = self.thunks[(address - THUNKS) // 16]
        esp = mu.reg_read(ux.UC_X86_REG_ESP)
        if name in self.STEAM:
            self.steam_call(mu, name, esp)
            return
        if name not in self.ARGUMENTS:
            self.error = f"the unpacker called {dll}!{name}, which prepare.py does not provide"
            mu.emu_stop()
            return
        count = self.ARGUMENTS[name]
        caller, *args = struct.unpack(f"<{count + 1}I", mu.mem_read(esp, 4 * (count + 1)))
        result = 1
        if name in ("LoadLibraryA", "GetModuleHandleA"):
            module = self.string(args[0])
            result = self.modules.setdefault(module, 0x60000000 + 0x10000 * len(self.modules))
        elif name == "GetProcAddress":
            module = next(n for n, handle in self.modules.items() if handle == args[0])
            result = self.thunk(module, self.string(args[1]) if args[1] >> 16 else f"#{args[1]}")
        elif name == "VirtualAlloc":
            result = self.heap
            self.heap += (args[1] + 0xffff) & ~0xffff
            if self.heap > HEAP + HEAP_SIZE:
                self.error = "the unpacker asked for more memory than expected"
                mu.emu_stop()
                return
        elif name == "VirtualProtect":
            mu.mem_write(args[3], struct.pack("<I", 0x40))
        elif name in ("MessageBoxA", "ExitProcess"):
            self.error = self.string(args[1]) if name == "MessageBoxA" else "the unpacker gave up"
            mu.emu_stop()
            return
        mu.reg_write(ux.UC_X86_REG_EAX, result)
        mu.reg_write(ux.UC_X86_REG_ESP, esp + 4 * (count + 1))
        mu.reg_write(ux.UC_X86_REG_EIP, caller)

    def steam_call(self, mu, name, esp):
        """Passes the real Steam client's answers to the unpacker, which decides what they mean."""
        caller, *args = struct.unpack("<5I", mu.mem_read(esp, 20))
        if self.ownership is None:
            self.ownership = steam_ownership(STEAM_APP)
            print("Steam's answer: startup %d, check %d, subscribed %d" % self.ownership)
        started, checked, subscribed = self.ownership
        result = 1
        if name == "SteamStartup":
            result = started
        elif name == "SteamIsAppSubscribed":
            if args[0] != int(STEAM_APP):
                raise SystemExit(f"the unpacker asked Steam about app {args[0]}, not {STEAM_APP}")
            result = checked
            mu.mem_write(args[1], struct.pack("<i", subscribed))
        mu.reg_write(ux.UC_X86_REG_EAX, result & 0xffffffff)
        mu.reg_write(ux.UC_X86_REG_ESP, esp + 4)
        mu.reg_write(ux.UC_X86_REG_EIP, caller)

    def run(self, entry):
        try:
            self.mu.emu_start(entry, UNPACKER_EXIT)
        except unicorn.UcError as e:
            eip = self.mu.reg_read(ux.UC_X86_REG_EIP)
            raise SystemExit(f"unpacking failed at 0x{eip:08x}: {self.error or e}")
        if self.error:
            raise SystemExit(self.error)
        if self.mu.reg_read(ux.UC_X86_REG_EIP) != UNPACKER_EXIT:
            raise SystemExit("the unpacker stopped before reaching its exit")
        return self.mu.reg_read(ux.UC_X86_REG_EAX), bytes(self.mu.mem_read(self.base, self.size))


def build_executable(image, entry_rva):
    """The unpacked image as a PE whose file layout equals its memory layout."""
    out = bytearray(image)
    pe = struct.unpack_from("<I", out, 0x3c)[0]
    optional = struct.unpack_from("<H", out, pe + 20)[0]
    struct.pack_into("<H", out, pe + 6, len(SECTIONS))
    struct.pack_into("<I", out, pe + 40, entry_rva)
    struct.pack_into("<II", out, pe + 56, 0x1000, 0x1000)
    struct.pack_into("<I", out, pe + 84, 0x1000)
    struct.pack_into("<II", out, pe + 24 + 104, 0, 0)
    header = pe + 24 + optional
    out[header:0x1000] = bytes(0x1000 - header)
    for name, start, end, flags in SECTIONS:
        struct.pack_into("<8sIIIIIIHHI", out, header, name, end - start, start, end - start, start, 0, 0, 0, 0, flags)
        header += 40
    return bytes(out)


def unpack(path, out):
    data = path.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if digest != PACKED_SHA256:
        raise SystemExit(f"{path} is not the supported Steam release (SHA-256 {digest})")
    image, base, entry, imports = map_image(data)
    unpacker = Unpacker(image, base, imports)
    original_entry, unpacked = unpacker.run(entry)
    slots = []
    for offset in range(0, len(unpacked) - 3, 4):
        index, rest = divmod(struct.unpack_from("<I", unpacked, offset)[0] - THUNKS, 16)
        if rest == 0 and 0 <= index < len(unpacker.thunks):
            dll, name = unpacker.thunks[index]
            slots.append({"slot": f"0x{base + offset:08x}", "dll": dll, "name": name})
    (out / "hitman2_unpacked.exe").write_bytes(build_executable(unpacked, original_entry - base))
    listing = {"packed_sha256": digest, "image_base": f"0x{base:08x}", "entry": f"0x{original_entry:08x}", "imports": slots}
    (out / "hitman2_imports.json").write_text(json.dumps(listing, indent=1))
    # The same bytes on every system: the program checks them.
    (out / "hitman2_imports.txt").write_bytes("".join(f"{s['slot']} {s['dll']} {s['name']}\r\n" for s in slots).encode())
    print(f"unpacked hitman2.exe: entry 0x{original_entry:08x}, {len(slots)} imports from {len({s['dll'] for s in slots})} DLLs")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--install", type=Path, help="the game's folder; found through Steam when omitted")
    parser.add_argument("--prepare-cache", action="store_true", help="stage only the runtime files in the launcher's temporary folder")
    args = parser.parse_args()
    install = args.install or steam_install()
    if not install or not (install / "hitman2.exe").exists():
        raise SystemExit("Hitman 2 was not found; pass its folder with --install")
    print(f"install: {install}")
    if args.prepare_cache:
        unpack(install / "hitman2.exe", SOURCE)
        return
    out = SOURCE / "original"
    out.mkdir(exist_ok=True)
    for name in MODULES:
        shutil.copy2(install / name, out / name)
    unpack(out / "hitman2.exe", out)


if __name__ == "__main__":
    main()
