#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

cmake --build build-dynarmic --target test_w10m_shell >/tmp/ffubox_build_last.log 2>&1 || {
  echo "BUILD FAILED:"
  tail -n 40 /tmp/ffubox_build_last.log
  exit 1
}

rm -f /tmp/ffubox_starthost_frame.ppm
LOG="/tmp/ffubox_shell_last.log"

set +e
FFUBOX_WATCHDOG_SECS=25 ./build-dynarmic/test_w10m_shell >"$LOG" 2>&1
RUN_RC=$?
set -e

python3 - "$LOG" "$RUN_RC" <<'PY'
import os, re, sys

log_path, run_rc = sys.argv[1], int(sys.argv[2])
text = open(log_path, "r", errors="replace").read()

# Focus on StartHost.exe summary lines if present
start_exit = "unknown"
m = re.search(r"StartHost\.exe.*?(?:exit|ExitCode)=([^\s,]+)", text)
if m:
    start_exit = m.group(1)

syscalls = "0"
unimpl_nt = "0"
m = re.search(r"StartHost\.exe.*?syscalls=(\d+).*?unimpl_nt=(\d+)", text)
if m:
    syscalls, unimpl_nt = m.group(1), m.group(2)

# Faults / CPU LastError
last_err = "<none>"
m_err = re.findall(r"CPU LastError=([^\n]+)", text)
if m_err:
    last_err = m_err[-1].strip()
fault_lines = re.findall(r"(?:Memory fault|RaiseFailFastException|FailFast)", text)
faults = "0" if (last_err == "<none>" and not fault_lines) else f"{len(fault_lines)} (LastError={last_err})"

# D3D11Hle summary (take last match for StartHost.exe)
present = "0"
nonzero_px = "0"
draw_indexed = "0"
rtvs_srvs = "0/0"
vs_ps = "0/0"

m = re.findall(r"Present count\s*:\s*(\d+)\s*\([^)]*nonzero_px=(\d+)", text)
if m:
    present, nonzero_px = m[-1]

m = re.findall(r"DrawIndexed calls\s*:\s*(\d+)", text)
if m:
    draw_indexed = m[-1]

m = re.findall(r"RTVs / SRVs\s*:\s*(\d+\s*/\s*\d+)", text)
if m:
    rtvs_srvs = m[-1].replace(" ", "")

m = re.findall(r"VS / PS created\s*:\s*(\d+\s*/\s*\d+)", text)
if m:
    vs_ps = m[-1].replace(" ", "")

# Finite VB / CB0 from RasterizeDrawLocked logs
has_mat_yes = len(re.findall(r"has_mat=yes", text))
has_mat_no = len(re.findall(r"has_mat=no", text))
if has_mat_yes > 0 and has_mat_no == 0:
    finite_cb0 = f"yes ({has_mat_yes})"
elif has_mat_yes > 0:
    finite_cb0 = f"partial ({has_mat_yes}y/{has_mat_no}n)"
elif has_mat_no > 0:
    finite_cb0 = f"no ({has_mat_no})"
else:
    finite_cb0 = "unknown"

nan_fb_yes = len(re.findall(r"nan_fb=yes", text))
nan_fb_no = len(re.findall(r"nan_fb=no", text))
if nan_fb_yes > 0:
    finite_vb = f"no (nan_fb={nan_fb_yes})"
elif nan_fb_no > 0:
    finite_vb = f"yes ({nan_fb_no})"
elif re.search(r"Rasterize\(DrawIndexed", text):
    finite_vb = "yes"
else:
    finite_vb = "unknown"

# Sample unique RGB colors from /tmp/ffubox_starthost_frame.ppm
ppm_path = "/tmp/ffubox_starthost_frame.ppm"
unique_rgb = 0
ppm_info = "missing"
if os.path.exists(ppm_path):
    with open(ppm_path, "rb") as f:
        header = f.readline().strip()
        # Skip comments
        line = f.readline()
        while line.startswith(b"#"):
            line = f.readline()
        w, h = map(int, line.split())
        maxv = int(f.readline().strip())
        data = f.read()
    ppm_info = f"{w}x{h}"
    # Strided sample (every 16th pixel) for speed, plus exact if small
    step = 16 * 3
    colors = set()
    for i in range(0, len(data) - 2, step):
        colors.add((data[i], data[i+1], data[i+2]))
        if len(colors) >= 1000:
            break
    unique_rgb = len(colors)

print("=== FFUBox StartHost Scorecard ===")
print(f"runner_rc={run_rc}  exit={start_exit}  faults={faults}")
print(f"syscalls={syscalls}  unimpl_nt={unimpl_nt}  Present={present}  DrawIndexed={draw_indexed}")
print(f"RTVs/SRVs={rtvs_srvs}  VS/PS={vs_ps}  finite_vb={finite_vb}  finite_cb0={finite_cb0}")
print(f"nonzero_px={nonzero_px}  ppm={ppm_info}  unique_rgb_colors={unique_rgb}")
print("==================================")
PY
