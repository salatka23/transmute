"""Independent little-endian answers for the freestanding x64 Shell fixture."""
import json
from pathlib import Path, PureWindowsPath
import struct
import subprocess
import sys
import tempfile
import time
from uuid import UUID


DRIVE = PureWindowsPath("C:/")
HOME = DRIVE / "Users" / "Transmute"
LOCAL = HOME / "AppData" / "Local"
ROAMING = HOME / "AppData" / "Roaming"
COMMON = DRIVE / "ProgramData"
PUBLIC = DRIVE / "Users" / "Public"
STARTUP = ROAMING / "Microsoft" / "Windows" / "Start Menu" / "Programs" / "Startup"

# Microsoft Learn, KNOWNFOLDERID (AMD64) and Environment.SpecialFolder.
# Input GUIDs use Python's UUID.bytes_le. The expected path is never sent
# to the guest. The two desktop CSIDLs deliberately share a GUID.
LOCATIONS = (
    ("b4bfcc3a-db2c-424c-b029-7fe99a87c641",    0, HOME / r"Desktop"),
    ("b4bfcc3a-db2c-424c-b029-7fe99a87c641",   16, HOME / r"Desktop"),
    ("fdd39ad0-238f-46af-adb4-6c85480369c7",    5, HOME / r"Documents"),
    ("4bd8d571-6d19-48d3-be97-422220080e43",   13, HOME / r"Music"),
    ("33e28130-4e1e-4676-835a-98395c3bc3bb",   39, HOME / r"Pictures"),
    ("18989b1d-99b5-455b-841c-ab7c74e4ddfc",   14, HOME / r"Videos"),
    ("5e6c858f-0e22-4760-9afe-ea3317b67173",   40, HOME),
    ("1777f761-68ad-4d8a-87bd-30b759fa33dd",    6, HOME / r"Favorites"),
    ("374de290-123f-4565-9164-39c4925e467b", None, HOME / r"Downloads"),
    ("4c5c32ff-bb9d-43b0-b5b4-2d72e54eaaa4", None, HOME / r"Saved Games"),
    ("7d1d3a04-debb-4115-95cf-2f29da2920da", None, HOME / r"Searches"),
    ("bfb9d5e0-c6a9-404c-b2b2-ae6db6af4968", None, HOME / r"Links"),
    ("56784854-c6cb-462b-8169-88e350acb882", None, HOME / r"Contacts"),
    ("31c0dd25-9439-4f12-bf41-7ff4eda38722", None, HOME / r"3D Objects"),
    ("ab5fb87b-7ce2-4f83-915d-550846c9537b", None, HOME / r"Pictures\Camera Roll"),
    ("3b193882-d3ad-4eab-965a-69829d1fb59f", None, HOME / r"Pictures\Saved Pictures"),
    ("69d2cf90-fc33-4fb7-9a0c-ebb0f0fcb43c", None, HOME / r"Pictures\Slide Shows"),
    ("b7bede81-df94-4682-a7d8-57a52620b86f", None, HOME / r"Pictures\Screenshots"),
    ("de92c1c7-837f-4f69-a3bb-86e631204a23", None, HOME / r"Music\Playlists"),
    ("a52bba46-e9e1-435f-b3d9-28daa648c0f6", None, HOME / r"OneDrive"),
    ("339719b5-8c47-4894-94c2-d8f77add44a6", None, HOME / r"OneDrive\Pictures"),
    ("767e6811-49cb-4273-87c2-20f355e1085b", None, HOME / r"OneDrive\Pictures\Camera Roll"),
    ("24d89e24-2f19-4534-9dde-6a6671fbb8fe", None, HOME / r"OneDrive\Documents"),
    ("a520a1a4-1780-4ff6-bd18-167343c5af16", None, HOME / r"AppData\LocalLow"),

    ("f1b32785-6fba-4fcf-9d55-7b8e7f157091",   28, LOCAL),
    ("5cd7aee2-2219-4a67-b85d-6c9ce15660cb", None, LOCAL / r"Programs"),
    ("bcbd3057-ca5c-4622-b42d-bc56db0ae516", None, LOCAL / r"Programs\Common"),
    ("352481e8-33be-4251-ba85-6007caedcf9d",   32, LOCAL / r"Microsoft\Windows\Temporary Internet Files"),
    ("d9dc8a3b-b784-432e-a781-5a1130a75963",   34, LOCAL / r"Microsoft\Windows\History"),
    ("9e52ab10-f80d-49df-acb8-4330f5687855",   59, LOCAL / r"Microsoft\Windows\Burn\Burn"),
    ("a3918781-e5f2-4890-b3d9-a7e54332328c", None, LOCAL / r"Microsoft\Windows\Application Shortcuts"),
    ("b2c5e279-7add-439f-b28c-c41fe1bbf672", None, LOCAL / r"Desktop"),
    ("559d40a3-a036-40fa-af61-84cb430a4d34", None, LOCAL / r"ProgramData"),
    ("7be16610-1f7f-44ac-bff0-83e15f2ffca1", None, LOCAL / r"Documents"),
    ("7cfbefbc-de1f-45aa-b843-a542ac536cc9", None, LOCAL / r"Favorites"),

    ("3eb685db-65f9-4cf6-a03a-e3ef65729f3d",   26, ROAMING),
    ("52a4f021-7b75-48a9-9f6b-4b87a210bc8f", None, ROAMING / r"Microsoft\Internet Explorer\Quick Launch"),
    ("9e3995ab-1f9c-4f13-b827-48b24b6c7174", None, ROAMING / r"Microsoft\Internet Explorer\Quick Launch\User Pinned"),
    ("008ca0b1-55b4-4c56-b8a8-4de4b299d3be", None, ROAMING / r"Microsoft\Windows\AccountPictures"),
    ("2b0f765d-c0e9-4171-908e-08a611b84ff6",   33, ROAMING / r"Microsoft\Windows\Cookies"),
    ("c5abbf53-e17f-4121-8900-86626fc2c973",   19, ROAMING / r"Microsoft\Windows\Network Shortcuts"),
    ("9274bd8d-cfd1-41c3-b35e-b13f55a758f4",   27, ROAMING / r"Microsoft\Windows\Printer Shortcuts"),
    ("1b3ea5dc-b587-4786-b4ef-bd1dc332aeae", None, ROAMING / r"Microsoft\Windows\Libraries"),
    ("a63293e8-664e-48db-a079-df759e0509f7",   21, ROAMING / r"Microsoft\Windows\Templates"),
    ("ae50c081-ebd2-438a-8655-8a092e34987a",    8, ROAMING / r"Microsoft\Windows\Recent"),
    ("8983036c-27c0-404b-8f08-102d10dcfd74",    9, ROAMING / r"Microsoft\Windows\SendTo"),
    ("625b53c3-ab48-4ec1-ba1f-a1ef4146fc19",   11, ROAMING / r"Microsoft\Windows\Start Menu"),
    ("a77f5d77-2e2b-44c3-a6a2-aba601054a51",    2, ROAMING / r"Microsoft\Windows\Start Menu\Programs"),
    ("724ef170-a42d-4fef-9f26-b60e846fba4f",   48, ROAMING / r"Microsoft\Windows\Start Menu\Programs\Administrative Tools"),
    ("b97d20bb-f46a-4c97-ba10-5e3608430854",    7, ROAMING / r"Microsoft\Windows\Start Menu\Programs\Startup"),

    ("62ab5d82-fdc1-4dc3-a9dd-070d1d495d97",   35, COMMON),
    ("0139d44e-6afe-49f2-8690-3dafcae6ffb8",   23, COMMON / r"Microsoft\Windows\Start Menu\Programs"),
    ("d0384e7d-bac3-4797-8f14-cba229b392b5",   47, COMMON / r"Microsoft\Windows\Start Menu\Programs\Administrative Tools"),
    ("a4115719-d62e-491d-aa7c-e74b8be3b067",   22, COMMON / r"Microsoft\Windows\Start Menu"),
    ("82a5ea35-d9cd-47c5-9629-e15d2f714e6e",   24, COMMON / r"Microsoft\Windows\Start Menu\Programs\Startup"),
    ("b94237e7-57ac-4347-9151-b08c6c32d1f7",   45, COMMON / r"Microsoft\Windows\Templates"),
    ("48daf80b-e6cf-4f4e-b800-0e69d84ee384", None, COMMON / r"Microsoft\Windows\Libraries"),
    ("c1bae2d0-10df-4334-bedd-7aa20b227a9d",   58, COMMON / r"OEM Links"),

    ("dfdf76a2-c82a-4d63-906a-5644ac457385", None, PUBLIC),
    ("c4aa340d-f20f-4863-afef-f87ef2e6ba25",   25, PUBLIC / r"Desktop"),
    ("ed4824af-dce4-45a8-81e2-fc7965083634",   46, PUBLIC / r"Documents"),
    ("3d644c9b-1fb8-4f30-9b45-f670235f79c0", None, PUBLIC / r"Downloads"),
    ("b6ebfb86-6907-413c-9af7-4fc2abf07cc5",   54, PUBLIC / r"Pictures"),
    ("3214fab5-9757-4298-bb61-92a9deaa44ff",   53, PUBLIC / r"Music"),
    ("2400183a-6185-49fb-a2d8-4a392a602ba3",   55, PUBLIC / r"Videos"),
    ("0482af6c-08f1-4c34-8c90-e17ec98b1e17", None, PUBLIC / r"AccountPictures"),

    ("0762d272-c50a-4bb0-a382-697dcd729b80", None, DRIVE / r"Users"),
    ("f38bf404-1d43-42f2-9305-67de0b28fc23",   36, DRIVE / r"Windows"),
    ("1ac14e77-02e7-4e5d-b744-2eb1ae5198b7",   37, DRIVE / r"Windows\System32"),
    ("d65231b0-b2f1-4857-a4ce-a8e7c6ea7d27",   41, DRIVE / r"Windows\SysWOW64"),
    ("fd228cb7-ae11-4ae3-864c-16f3910ab8fe",   20, DRIVE / r"Windows\Fonts"),
    ("8ad10c31-2adb-4296-a8f7-e4701232c972",   56, DRIVE / r"Windows\Resources"),
    ("2a00375e-224c-49de-b8d1-440df7ef3ddc",   57, DRIVE / r"Windows\Resources\0409"),
    ("905e63b6-c1bf-494e-b29c-65b732d3d21a",   38, DRIVE / r"Program Files"),
    ("7c5a40ef-a0fb-4bfc-874a-c0f2e0b9fa8e",   42, DRIVE / r"Program Files (x86)"),
    ("6d809377-6af0-444b-8957-a3773f02200e", None, DRIVE / r"Program Files"),
    ("f7f1ed05-9f6d-47a2-aaae-29d317c6f066",   43, DRIVE / r"Program Files\Common Files"),
    ("de974d24-d9c6-4d3e-bf91-f4455120b917",   44, DRIVE / r"Program Files (x86)\Common Files"),
    ("6365d5a7-0f0d-45e5-87f6-0da56b6a4f7d", None, DRIVE / r"Program Files\Common Files"),
)
VIRTUAL = (
    "0ac0837c-bbf8-452a-850d-79d08e667ca7",  # ComputerFolder
    "d20beec4-5ca8-4905-ae3b-bf251ea09b53",  # NetworkFolder
    "1e87508d-89c2-42f0-8a7e-645a0f50ca58",  # AppsFolder
    "82a74aeb-aeb4-465c-a014-d097ee346d63",  # ControlPanelFolder
    "b7534046-3ecb-4c18-be4e-64cd4cb7d6ac",  # RecycleBinFolder
    "76fc4e2d-d6ad-4519-a663-37bd56068185",  # PrintersFolder
    "4d9f7874-4e0c-4904-967b-40b0d20c3e4b",  # InternetFolder
    "6f0cd92b-2e97-45d1-88ff-b0d186b8dedd",  # ConnectionsFolder
    "f3ce0f7c-4901-4acc-8648-d5d44b04ef8f",  # UsersFiles
    "a302545d-deff-464b-abe8-61c8648d939b",  # UsersLibraries
    "190337d1-b8ca-4121-a639-6d472d16972a",  # SearchHome
    "ee32e446-31ca-4aba-814f-a5ebd2fd6d5e",  # SEARCH_CSC
    "98ec0e18-2098-4d44-8644-66979315a281",  # SEARCH_MAPI
    "de61d971-5ebc-4f02-a3a9-6c82895e5c04",  # AddNewPrograms
    "df7266ac-9274-4867-8d55-3bd661de872d",  # ChangeRemovePrograms
    "a305ce99-f527-492b-8b1a-7e76fa98d6e4",  # AppUpdates
    "4bfefb45-347d-4006-a5be-ac0cb0567192",  # ConflictFolder
    "0f214138-b1d3-4a90-bba9-27cbc0c5389a",  # SyncSetupFolder
    "43668bf8-c14e-49b2-97c9-747784d784b7",  # SyncManagerFolder
    "289a9a43-be44-4057-a41b-587a76d7e7f9",  # SyncResultsFolder
)
INVALID, POINTER, NO_TRANSLATION = 0x80070057, 0x80004003, 0x80070459


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def ansi(text):
    return str(text).encode("utf-8") + b"\0"


def wide(text):
    return str(text).encode("utf-16le") + b"\0\0"


def reference():
    data = bytearray()
    outputs = []
    for guid, legacy, location in LOCATIONS:
        data.extend(UUID(guid).bytes_le + words(legacy if legacy is not None else 0xffffffff))
        encoded = words(0) + wide(location)
        if legacy is not None:
            encoded += ansi(location) + wide(location)
        outputs.append((f"{guid} CSIDL {legacy}", encoded))
    for guid in VIRTUAL:
        data.extend(UUID(guid).bytes_le + words(0xffffffff))
        outputs.append((f"virtual {guid}", words(0x80004005)))
    # An unregistered ID and one that differs from Downloads only in Data4.
    for guid in ("00000000-0000-0000-0000-000000000000", "374de290-123f-4565-9164-39c4925e467a"):
        data.extend(UUID(guid).bytes_le + words(0xffffffff))
        outputs.append((f"unknown {guid}", words(INVALID)))

    downloads = wide(HOME / "Downloads")
    outputs.extend([
        ("invalid folder queries", words(0x80070003, INVALID, POINTER, INVALID,
                                          INVALID, INVALID, INVALID, POINTER)),
        ("created and reallocated", downloads * 2),
        ("default user", wide(r"C:\Users\Default\Downloads") + wide(r"C:\Users\Default\Documents")),
        ("process tokens", downloads + words(0x80070006, 0x80070005)),
        ("startup PIDL", ansi(STARTUP) + wide(STARTUP)),
        ("directory occupied by file", words(0x80070003, 0x800700b7)),
    ])

    # Offset results are in bytes for A and UTF-16 code units for W. The
    # latter deliberately crosses a surrogate pair in the directory.
    narrow_file = r"C:\base\資料\café.δ"
    without_suffix = r"C:\base\資料\café"
    wide_file = "C:\\🌱\\dir\\résumé.exe"
    offsets_a = words(len("C:\\base\\資料\\".encode()), len(without_suffix.encode()))
    offsets_w = words(len("C:\\🌱\\dir\\".encode("utf-16le")) // 2,
                      len("C:\\🌱\\dir\\résumé".encode("utf-16le")) // 2)
    outputs.extend([
        ("A pointers", ansi(narrow_file) + offsets_a + ansi(without_suffix)
         + words(len(without_suffix.encode())) + ansi("café")),
        ("W pointers", wide(wide_file) + offsets_w + wide("résumé")),
        ("append and remove", ansi(r"C:\two\leaf.txt") + ansi(r"C:\two")),
        ("canonical roots", wide("C:\\a\\") + wide(r"C:\a\child")),
        ("UNC root", wide(r"\\server\share\new") + wide(r"\\server\share")),
        ("preserve path forms", ansi("D:\\trailing\\") + ansi("e:relative") + ansi(r"\first\next\last")),
        ("relative, drive, network", words(1, 0, 25, 0xffffffff, 1, 0)),
        ("prefix metadata", words(16, 0, 1, 1, 2, 2)),
        ("malformed ACP and overflow", words(1113, 1113, 1113)),
        ("wildcard BOOL", words(1, 1, 1, 1, 0, 1, 1, 1)),
        ("wildcard HRESULT", words(1, 0, 0, 0, 1, 1, 0, INVALID, INVALID, NO_TRANSLATION)),
        ("null wildcard", words(0)),
        ("compact", ansi("My Fil...") + wide("D:/D.../File.txt") + ansi(r"C:\D...\File.txt")
         + wide(r"...\veryl...") + ansi("x...") + wide("x...") + ansi(r"C:\abc") + ansi("..") + wide("")),
    ])

    def url(text, encoding, capacity):
        payload = encoding(text)
        required = len(payload) // (2 if encoding is wide else 1)
        result = words(POINTER, required) if capacity < required else words(0, required-1) + payload
        outputs.append((f"URL {text} {encoding.__name__}[{capacity}]", result))

    url(r"C:\A B", ansi, 7)
    url(r"C:\A B", wide, 6)
    url(r"d:\a\é\🌱", ansi, 260)
    url(r"d:\a\é\🌱", wide, 260)
    url(r"\\files.example\share\one two+%20.bin", ansi, 260)
    url(r"\\server\share\資料%23x", wide, 260)
    url(r"e:\dir\path", ansi, 260)
    url(r"C:\Local\file", wide, 260)
    url(r"C:\é", ansi, 5)
    url(r"C:\é", wide, 5)
    outputs.append(("bad URL, nulls and flags", words(INVALID, 42, INVALID, 52, NO_TRANSLATION, 260,
                                                       INVALID, INVALID, INVALID)))
    return bytes(data), outputs


def inspect(runner, image):
    proc = subprocess.run([runner, "--inspect-imports", image], stdin=subprocess.DEVNULL,
                          capture_output=True, check=True, timeout=5)
    info = json.loads(proc.stdout)
    if info["machine"] != "amd64" or info["dll"]:
        raise SystemExit("Shell fixture must be an AMD64 PE executable")
    imports = info["imports"]
    missing = [row for row in imports if row["binding"] != "service"]
    if missing:
        raise SystemExit(f"Unresolved guest imports {missing}")
    for dll in ("shell32", "shlwapi"):
        symbols = Path(__file__).with_name(f"shell_paths_{dll}.def").read_text().split("EXPORTS")[1]
        expected = set(symbols.split())
        actual = {row["target"] for row in imports if row["library"] == dll + ".dll"}
        if actual != expected:
            raise SystemExit(f"{dll} import difference {sorted(actual ^ expected)}")
    if {row["library"] for row in imports} != {"shell32.dll", "shlwapi.dll", "kernel32.dll", "ole32.dll"}:
        raise SystemExit("Unexpected DLL in Shell fixture")


def check_output(engine, output, cases):
    offset = 0
    for name, reference_bytes in cases:
        got = output[offset:offset+len(reference_bytes)]
        if got != reference_bytes:
            first = next((i for i, pair in enumerate(zip(got, reference_bytes))
                          if pair[0] != pair[1]), len(got))
            raise SystemExit(f"{engine} {name} mismatch at byte {offset + first}, "
                             f"got {got[first:first+24].hex()}, expected {reference_bytes[first:first+24].hex()}")
        offset += len(reference_bytes)
    if offset != len(output):
        raise SystemExit(f"{engine} unexpected {len(output)-offset} trailing bytes")


def run(runner, image, scratch, engine, data, cases):
    with tempfile.TemporaryDirectory(dir=scratch) as root:
        base = Path(root).resolve()
        drive = base / "drive"
        (drive / "資料").mkdir(parents=True)
        (drive / "資料" / "café.txt").write_bytes(b"fixture")
        (drive / "folder-ids.bin").write_bytes(data)
        outside = base / "outside"
        outside.mkdir()
        (outside / "file").write_bytes(b"unchanged")
        (drive / "escape").symlink_to(outside, target_is_directory=True)
        start = time.perf_counter()
        proc = subprocess.run([runner, "--engine", engine, "--prefix", drive, "--stats", image],
                              stdin=subprocess.DEVNULL, capture_output=True, timeout=20)
        elapsed = (time.perf_counter()-start)*1000
        try:
            stats = json.loads(proc.stderr)
        except (ValueError, UnicodeError):
            raise SystemExit(f"{engine} exit {proc.returncode}, stderr {proc.stderr[-900:]!r}") from None
        if proc.returncode or stats["exit_code"] or stats["exceptions"] or stats["fallback"]:
            raise SystemExit(f"{engine} guest line {stats['exit_code']}, exit {proc.returncode}, "
                             f"{stats['exceptions']} exceptions, {stats['fallback']} fallback, "
                             f"{len(proc.stdout)} output bytes")
        if ((stats["jit_instructions"] > 0) != (engine == "jit") or
                (stats["interpreted"] > 0) != (engine == "interp") or
                stats["appkit_events"] or stats["workers"]):
            raise SystemExit(f"{engine} unexpected execution mode or UI activity")
        check_output(engine, proc.stdout, cases)
        user = drive / "Users" / "Transmute"
        startup = drive.joinpath(*STARTUP.parts[1:])
        if not (startup.is_dir() and (user / "Downloads").is_dir() and
                (user / "Pictures" / "Screenshots").is_file() and
                (outside / "file").read_bytes() == b"unchanged" and
                (drive / "folder-ids.bin").read_bytes() == data):
            raise SystemExit(f"{engine} unexpected guest directory or file contents")
        if any((drive / name).exists() for name in ("Users/Default", "Windows", "ProgramData", "Program Files")):
            raise SystemExit(f"{engine} a lookup created an unrequested folder")
        print(f"shell paths {engine} {len(proc.stdout)} exact bytes, {stats['services']} services, "
              f"{stats['jit_instructions']} JIT / {stats['interpreted']} interpreted instructions, "
              f"{stats['fallback']} fallback, {elapsed:.2f} ms")


def main():
    before = time.perf_counter()
    data, cases = reference()
    elapsed = (time.perf_counter()-before)*1000
    byte_count = sum(len(payload) for _, payload in cases)
    print(f"shell reference {len(data)//20} folder queries, {len(cases)} output groups, "
          f"{byte_count} bytes, {elapsed:.3f} ms")
    if sys.argv[1:] == ["--reference-only"]:
        check_output("reference", b"".join(payload for _, payload in cases), cases)
        return
    if len(sys.argv) != 4:
        raise SystemExit("verify.py RUNNER SHELL_PATHS.EXE SCRATCH | --reference-only")
    runner, image, scratch = map(Path, sys.argv[1:])
    inspect(runner, image)
    for engine in ("interp", "jit"):
        run(runner, image, scratch, engine, data, cases)


if __name__ == "__main__":
    main()
