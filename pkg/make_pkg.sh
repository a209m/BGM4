#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

EBOOT_ELF="${1:-${REPO_ROOT}/build-ps4/eboot.elf}"
EBOOT2_ELF="${2:-${REPO_ROOT}/build-ps4/eboot2.elf}"
OUT_DIR="${3:-${REPO_ROOT}/build-ps4/pkg}"
SFO_JSON="${SCRIPT_DIR}/param.sfo.json"
ICON0_PATH="${ICON0_PATH:-${SCRIPT_DIR}/sce_sys/icon0.png}"

if [[ -z "${OO_PS4_TOOLCHAIN:-}" ]]; then
    echo "ERROR: OO_PS4_TOOLCHAIN environment variable is not set." >&2
    exit 1
fi
if [[ ! -d "${OO_PS4_TOOLCHAIN}" ]]; then
    echo "ERROR: OO_PS4_TOOLCHAIN directory does not exist: ${OO_PS4_TOOLCHAIN}" >&2
    exit 1
fi

find_tool() {
    local name="$1"
    if command -v "${name}" >/dev/null 2>&1; then
        command -v "${name}"
        return 0
    fi
    for dir in "${OO_PS4_TOOLCHAIN}/bin/linux" "${OO_PS4_TOOLCHAIN}/bin"; do
        if [[ -x "${dir}/${name}" ]]; then
            echo "${dir}/${name}"
            return 0
        fi
    done
    return 1
}

CREATE_FSELF="$(find_tool create-fself || true)"
if [[ -z "${CREATE_FSELF}" ]]; then
    echo "ERROR: create-fself not found in PATH or \$OO_PS4_TOOLCHAIN/bin[/linux]." >&2
    exit 1
fi

PKG_TOOL_KIND=""
PKG_TOOL_BIN=""
if PKG_TOOL_BIN="$(find_tool orbis-pub-cmd || true)" && [[ -n "${PKG_TOOL_BIN}" ]]; then
    PKG_TOOL_KIND="orbis-pub-cmd"
elif PKG_TOOL_BIN="$(find_tool PkgTool.Core || true)" && [[ -n "${PKG_TOOL_BIN}" ]]; then
    PKG_TOOL_KIND="PkgTool.Core"
else
    echo "ERROR: Neither orbis-pub-cmd nor PkgTool.Core found in PATH or \$OO_PS4_TOOLCHAIN/bin[/linux]." >&2
    exit 1
fi

for f in "${EBOOT_ELF}" "${EBOOT2_ELF}" "${SFO_JSON}" "${ICON0_PATH}"; do
    if [[ ! -f "${f}" ]]; then
        echo "ERROR: Required file missing: ${f}" >&2
        exit 1
    fi
done

run_pkg_tool() {
    if [[ -n "${PKGTOOL_LD_LIBRARY_PATH:-}" ]]; then
        DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 \
            LD_LIBRARY_PATH="${PKGTOOL_LD_LIBRARY_PATH}${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}" \
            "${PKG_TOOL_BIN}" "$@"
    else
        DOTNET_SYSTEM_GLOBALIZATION_INVARIANT=1 "${PKG_TOOL_BIN}" "$@"
    fi
}

mkdir -p "${OUT_DIR}"
OUT_DIR="$(cd "${OUT_DIR}" && pwd)"

STAGE_DIR="${OUT_DIR}/stage"
WORK_DIR="${OUT_DIR}/work"
GP4_PATH="${OUT_DIR}/bgm4.gp4"
PKG_PATH="${OUT_DIR}/BGM4.pkg"

rm -rf "${STAGE_DIR}" "${WORK_DIR}"
mkdir -p "${STAGE_DIR}/sce_sys" "${WORK_DIR}"
cp "${ICON0_PATH}" "${STAGE_DIR}/sce_sys/icon0.png"

STAGED_EXTRA_FILES=()
stage_optional_module() {
    local rel_dst="$1"
    shift
    for cand in "$@"; do
        if [[ -f "${cand}" ]]; then
            mkdir -p "${STAGE_DIR}/$(dirname "${rel_dst}")"
            cp "${cand}" "${STAGE_DIR}/${rel_dst}"
            STAGED_EXTRA_FILES+=("${rel_dst}")
            return 0
        fi
    done
    return 0
}
stage_optional_module "sce_module/libc.prx" \
    "${OO_PS4_TOOLCHAIN}/src/modules/libc.prx" \
    "${OO_PS4_TOOLCHAIN}/samples/hello_world/sce_module/libc.prx"
stage_optional_module "sce_module/libSceFios2.prx" \
    "${OO_PS4_TOOLCHAIN}/src/modules/libSceFios2.prx" \
    "${OO_PS4_TOOLCHAIN}/samples/hello_world/sce_module/libSceFios2.prx"
stage_optional_module "sce_sys/about/right.sprx" \
    "${OO_PS4_TOOLCHAIN}/src/modules/right.sprx" \
    "${OO_PS4_TOOLCHAIN}/samples/hello_world/sce_sys/about/right.sprx"

SYSTEM_VER_HEX="$(python3 -c 'import json,sys; print("0x%08x" % (int(json.load(open(sys.argv[1]))["SYSTEM_VER"]) & 0xFFFFFFFF))' "${SFO_JSON}")"
FSELF_FWVERSION="${FSELF_FWVERSION:-${SYSTEM_VER_HEX}}"
if [[ "${FSELF_FWVERSION,,}" != "${SYSTEM_VER_HEX,,}" ]]; then
    echo "WARNING: FSELF_FWVERSION (${FSELF_FWVERSION}) differs from param.sfo SYSTEM_VER (${SYSTEM_VER_HEX})." >&2
fi

FSELF_APPVERSION="${FSELF_APPVERSION:-0x00010000}"

FSELF_HELP="$("${CREATE_FSELF}" -h 2>&1 || true)"
FSELF_HELP+=$'\n'"$("${CREATE_FSELF}" --help 2>&1 || true)"
FSELF_EXTRA_ARGS=()
if [[ "${FSELF_HELP}" == *"--fwversion"* ]]; then
    FSELF_EXTRA_ARGS+=(--fwversion "${FSELF_FWVERSION}")
elif grep -Eq '(^|[[:space:]])-fwversion([[:space:]=]|$)' <<< "${FSELF_HELP}"; then
    FSELF_EXTRA_ARGS+=(-fwversion "${FSELF_FWVERSION}")
fi
if [[ "${FSELF_HELP}" == *"--appversion"* ]]; then
    FSELF_EXTRA_ARGS+=(--appversion "${FSELF_APPVERSION}")
elif grep -Eq '(^|[[:space:]])-appversion([[:space:]=]|$)' <<< "${FSELF_HELP}"; then
    FSELF_EXTRA_ARGS+=(-appversion "${FSELF_APPVERSION}")
fi

# Convert both companion (eboot2.elf) and UI app (eboot.elf) into signed FSELFs.
"${CREATE_FSELF}" -in="${EBOOT_ELF}" -out="${WORK_DIR}/eboot.oelf" \
    --eboot "${STAGE_DIR}/eboot.bin" --paid 0x3800000000000011 "${FSELF_EXTRA_ARGS[@]+"${FSELF_EXTRA_ARGS[@]}"}"
"${CREATE_FSELF}" -in="${EBOOT2_ELF}" -out="${WORK_DIR}/eboot2.oelf" \
    --eboot "${STAGE_DIR}/eboot2.bin" --paid 0x3800000000000011 "${FSELF_EXTRA_ARGS[@]+"${FSELF_EXTRA_ARGS[@]}"}"

# Guard against linker-induced +0x4000 entry shifts and duplicate PT_INTERP headers.
python3 - "${WORK_DIR}/eboot.oelf" "${WORK_DIR}/eboot2.oelf" <<'PY'
import struct
import sys

PT_LOAD = 1
PT_INTERP = 3
PF_X = 1

for path in sys.argv[1:]:
    with open(path, "rb") as fp:
        eh = fp.read(64)
        if len(eh) < 64 or eh[:4] != b"\x7fELF" or eh[4] != 2 or eh[5] != 1:
            raise SystemExit(f"ERROR: {path} is not a valid ELF64 LE file")
        e_entry, e_phoff = struct.unpack_from("<QQ", eh, 24)
        e_phentsize, e_phnum = struct.unpack_from("<HH", eh, 54)
        if e_phentsize < 56 or e_phnum == 0:
            raise SystemExit(f"ERROR: {path} has invalid program header table")
        fp.seek(e_phoff)
        ph_data = fp.read(e_phentsize * e_phnum)
        if len(ph_data) < e_phentsize * e_phnum:
            raise SystemExit(f"ERROR: {path} truncated program headers")

    interps = 0
    exec_loads = []
    for i in range(e_phnum):
        p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, _p_memsz, _p_align = (
            struct.unpack_from("<IIQQQQQQ", ph_data, i * e_phentsize)
        )
        if p_type == PT_INTERP:
            interps += 1
        elif p_type == PT_LOAD and (p_flags & PF_X) != 0:
            exec_loads.append((p_vaddr, p_filesz))

    if interps != 1:
        raise SystemExit(f"ERROR: {path} expected exactly 1 PT_INTERP, found {interps}")
    if not exec_loads:
        raise SystemExit(f"ERROR: {path} has no executable PT_LOAD segment")
    vaddr0, filesz0 = exec_loads[0]
    if vaddr0 != 0:
        raise SystemExit(
            f"ERROR: {path} executable PT_LOAD starts at 0x{vaddr0:x}, expected 0x0 "
            "(missing -Wl,--no-dynamic-linker?)"
        )
    if not (0 < e_entry < filesz0):
        raise SystemExit(
            f"ERROR: {path} entry point 0x{e_entry:x} outside executable PT_LOAD "
            f"[0x0, 0x{filesz0:x})"
        )
    print(f"OELF_OK {path}: entry=0x{e_entry:x} exec_vaddr=0x{vaddr0:x} interps={interps}")
PY

# Generate sce_sys/param.sfo deterministically from pkg/param.sfo.json.
python3 - "${SFO_JSON}" "${STAGE_DIR}/sce_sys/param.sfo" <<'PY'
import json
import struct
import sys

json_path, out_path = sys.argv[1], sys.argv[2]
with open(json_path, "r", encoding="utf-8") as fp:
    data = json.load(fp)

FIXED_MAX_LEN = {
    "APP_VER": 8,
    "CATEGORY": 4,
    "CONTENT_ID": 48,
    "FORMAT": 4,
    "TITLE": 128,
    "TITLE_ID": 12,
    "VERSION": 8,
}

def align4(n: int) -> int:
    return (n + 3) & ~3

items = sorted(data.items(), key=lambda kv: kv[0].encode("utf-8"))
key_table = bytearray()
data_table = bytearray()
entries = []

for key, value in items:
    key_off = len(key_table)
    key_table.extend(key.encode("utf-8") + b"\x00")

    data_off = len(data_table)
    if isinstance(value, bool):
        raise SystemExit(f"Unsupported bool SFO value for {key}")
    elif isinstance(value, int):
        fmt = 0x0404
        raw = struct.pack("<I", value & 0xFFFFFFFF)
        data_len = 4
        data_max = 4
        data_table.extend(raw)
    elif isinstance(value, str):
        fmt = 0x0204
        encoded = value.encode("utf-8") + b"\x00"
        data_len = len(encoded)
        data_max = max(FIXED_MAX_LEN.get(key, align4(data_len)), align4(data_len))
        data_table.extend(encoded)
        data_table.extend(b"\x00" * (data_max - data_len))
    else:
        raise SystemExit(f"Unsupported SFO type for {key}: {type(value)}")

    entries.append((key_off, fmt, data_len, data_max, data_off))

header_size = 20
index_size = 16 * len(entries)
key_table_start = header_size + index_size
key_pad = align4(len(key_table)) - len(key_table)
key_table.extend(b"\x00" * key_pad)
data_table_start = key_table_start + len(key_table)

with open(out_path, "wb") as out:
    out.write(struct.pack("<4sIIII", b"\x00PSF", 0x00000101, key_table_start, data_table_start, len(entries)))
    for entry in entries:
        out.write(struct.pack("<HHIII", *entry))
    out.write(key_table)
    out.write(data_table)
PY

CONTENT_ID="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["CONTENT_ID"])' "${SFO_JSON}")"
TIMESTAMP="$(date -u '+%Y-%m-%d %H:%M:%S')"

python3 - "${GP4_PATH}" "${TIMESTAMP}" "${CONTENT_ID}" "${STAGE_DIR}" "${STAGED_EXTRA_FILES[@]+"${STAGED_EXTRA_FILES[@]}"}" <<'PY'
import posixpath
import sys
from xml.sax.saxutils import escape, quoteattr

gp4_path, timestamp, content_id, stage_dir = sys.argv[1:5]
extra_files = sys.argv[5:]

rel_files = [
    "eboot.bin",
    "eboot2.bin",
    "sce_sys/param.sfo",
    "sce_sys/icon0.png",
] + extra_files

file_lines = [
    f'    <file targ_path={quoteattr(rel)} orig_path={quoteattr(f"{stage_dir}/{rel}")}/>'
    for rel in rel_files
]

tree = {}
for rel in rel_files:
    d = posixpath.dirname(rel)
    if not d:
        continue
    cur = tree
    for part in d.split("/"):
        cur = cur.setdefault(part, {})

def render_dirs(node, indent):
    lines = []
    for name in sorted(node):
        children = node[name]
        if children:
            lines.append(f'{indent}<dir targ_name={quoteattr(name)}>')
            lines.extend(render_dirs(children, indent + "  "))
            lines.append(f'{indent}</dir>')
        else:
            lines.append(f'{indent}<dir targ_name={quoteattr(name)}/>')
    return lines

files_xml = "\n".join(file_lines)
rootdir_xml = "\n".join(render_dirs(tree, "    "))

xml = f"""<?xml version="1.0" encoding="utf-8" standalone="yes"?>
<psproject fmt="gp4" version="1000">
  <volume>
    <volume_type>pkg_ps4_app</volume_type>
    <volume_id>PS4VOLUME</volume_id>
    <volume_ts>{escape(timestamp)}</volume_ts>
    <package content_id={quoteattr(content_id)} passcode="00000000000000000000000000000000" storage_type="digital50" app_type="full"/>
    <chunk_info chunk_count="1" scenario_count="1">
      <chunks>
        <chunk id="0" layer_no="0" label="Chunk #0"/>
      </chunks>
      <scenarios default_id="0">
        <scenario id="0" type="sp" initial_chunk_count="1" label="Scenario #0">0</scenario>
      </scenarios>
    </chunk_info>
  </volume>
  <files img_no="0">
{files_xml}
  </files>
  <rootdir>
{rootdir_xml}
  </rootdir>
</psproject>
"""
with open(gp4_path, "w", encoding="utf-8") as out:
    out.write(xml)
PY

rm -f "${PKG_PATH}"
if [[ "${PKG_TOOL_KIND}" == "orbis-pub-cmd" ]]; then
    run_pkg_tool img_create "${GP4_PATH}" "${PKG_PATH}"
else
    run_pkg_tool pkg_build "${GP4_PATH}" "${OUT_DIR}"
    if [[ ! -f "${PKG_PATH}" && -f "${OUT_DIR}/${CONTENT_ID}.pkg" ]]; then
        mv "${OUT_DIR}/${CONTENT_ID}.pkg" "${PKG_PATH}"
    fi
fi

if [[ ! -f "${PKG_PATH}" ]]; then
    echo "ERROR: Expected package not generated at ${PKG_PATH}" >&2
    exit 1
fi

echo "Built ${PKG_PATH}"
