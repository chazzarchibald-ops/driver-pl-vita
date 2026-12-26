#!/bin/bash
# build.sh (Port 12-24): DPLVitaFiles.exe with the C# compiler that is part of Windows (no download, no other program needed to run it).
set -euo pipefail; cd "$(dirname "$0")"; mkdir -p out; r=""; for f in res/*.tsv; do r="$r -resource:$f,$(basename $f)"; done
MSYS2_ARG_CONV_EXCL="*" /c/Windows/Microsoft.NET/Framework64/v4.0.30319/csc.exe -nologo -optimize+ -warn:4 -target:winexe -platform:anycpu -win32manifest:app.manifest $r -r:System.Windows.Forms.dll -r:System.Drawing.dll -out:out/DPLVitaFiles.exe Core.cs Look.cs Ui.cs Info.cs
ls -la out/DPLVitaFiles.exe; sha256sum out/DPLVitaFiles.exe | cut -c1-16
