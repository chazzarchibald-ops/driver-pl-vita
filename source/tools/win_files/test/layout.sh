#!/bin/bash
# layout.sh OUTDIR (Port 12-26): builds and runs layout.cs against the program's own sources
set -euo pipefail; cd "$(dirname "$0")/.."; mkdir -p "$1"; r=""; for f in res/*.tsv; do r="$r -resource:$f,$(basename $f)"; done
MSYS2_ARG_CONV_EXCL="*" /c/Windows/Microsoft.NET/Framework64/v4.0.30319/csc.exe -nologo -target:exe -win32manifest:app.manifest $r -r:System.Windows.Forms.dll -r:System.Drawing.dll -main:LayoutTest -out:layout_test.exe Core.cs Look.cs Ui.cs Info.cs 'test\layout.cs'
mv layout_test.exe "$1/"; for i in 0 1 2 3; do "$1/layout_test.exe" "$1" $i > "$1/part$i.txt" & done; wait; for i in 0 1 2 3; do head -${2:-12} "$1/part$i.txt" | grep BAD || true; tail -1 "$1/part$i.txt"; done; ! grep -h "windows," "$1"/part?.txt | grep -qv ' 0 BAD'
