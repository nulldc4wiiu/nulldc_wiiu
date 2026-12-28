#!/usr/bin/env python3
"""
Genera el pack ligero de portadas 256x256 JPEG (~15 KB c/u) indexadas por Product ID.
Usa System.Drawing nativo de Windows via powershell.exe (no requiere Pillow).
"""
import concurrent.futures, os, re, shutil, subprocess, sys, urllib.parse, urllib.request

OUT_DIR = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "../dreamcast-covers")
COVERS_DIR = os.path.join(OUT_DIR, "covers")
TMP_DIR = os.path.join(OUT_DIR, "_tmp_png")
os.makedirs(COVERS_DIR, exist_ok=True)
os.makedirs(TMP_DIR, exist_ok=True)

def win_path(p):
    return subprocess.check_output(["cygpath", "-w", p], text=True).strip()

db_src = open("wiiu/dc_serial_db.h", "r", encoding="utf-8").read()
raw_pairs = re.findall(r'\{\s*"([^"]+)",\s*"((?:[^"\\]|\\.)+)"\s*\}', db_src)
pairs = [(s, b.replace('\\"', '"').replace('\\\\', '\\')) for s, b in raw_pairs]
print(f"Leidos {len(pairs)} Product IDs desde wiiu/dc_serial_db.h")

by_box = {}
for serial, box in pairs:
    by_box.setdefault(box, []).append(serial)

BASE = "https://raw.githubusercontent.com/libretro-thumbnails/Sega_-_Dreamcast/master/Named_Boxarts/"
UA = {"User-Agent": "nullDC4WiiU-CoverPack/1.0"}

def download_png(args):
    idx, (box, serials) = args
    todo = [s for s in serials if not os.path.exists(os.path.join(COVERS_DIR, f"{s}.jpg"))]
    if not todo:
        return (None, [], len(serials), 0)
    url = BASE + urllib.parse.quote(box + ".png", safe="")
    try:
        req = urllib.request.Request(url, headers=UA)
        raw = urllib.request.urlopen(req, timeout=20).read()
        if len(raw) < 300 and raw.strip().endswith(b".png"):
            target = raw.decode("utf-8", errors="ignore").strip()
            req = urllib.request.Request(BASE + urllib.parse.quote(target, safe=""), headers=UA)
            raw = urllib.request.urlopen(req, timeout=20).read()
        tmp_png = os.path.join(TMP_DIR, f"{idx}.png")
        with open(tmp_png, "wb") as f:
            f.write(raw)
        return (tmp_png, todo, 0, 0)
    except Exception:
        return (None, [], 0, len(todo))

jobs = []
already = dl_fail = 0
items = list(enumerate(by_box.items()))
print(f">> 1/2 Descargando hasta {len(items)} portadas unicas...")
with concurrent.futures.ThreadPoolExecutor(max_workers=12) as ex:
    for i, (tmp_png, todo, sk, fl) in enumerate(ex.map(download_png, items), 1):
        already += sk
        dl_fail += fl
        if tmp_png and todo:
            jobs.append((tmp_png, todo))
        if i % 100 == 0 or i == len(items):
            print(f"   Descarga: {i}/{len(items)} | Nuevas={len(jobs)} | Ya existian={already} | Fallos={dl_fail}")

if jobs:
    jobs_file = os.path.join(OUT_DIR, "_jobs.txt")
    with open(jobs_file, "w", encoding="utf-8") as f:
        for tmp_png, todo in jobs:
            dsts = "|".join(win_path(os.path.join(COVERS_DIR, f"{s}.jpg")) for s in todo)
            f.write(f"{win_path(tmp_png)}\t{dsts}\n")

    ps1_file = os.path.join(OUT_DIR, "_convert.ps1")
    with open(ps1_file, "w", encoding="utf-8") as f:
        f.write(r"""param([string]$JobsPath)
Add-Type -AssemblyName System.Drawing
$enc = [System.Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' } | Select-Object -First 1
$ep = New-Object System.Drawing.Imaging.EncoderParameters(1)
$ep.Param[0] = New-Object System.Drawing.Imaging.EncoderParameter([System.Drawing.Imaging.Encoder]::Quality, [long]82)
$lines = [System.IO.File]::ReadAllLines($JobsPath, [System.Text.Encoding]::UTF8)
$ok = 0; $fail = 0; $n = 0
foreach ($line in $lines) {
    $n++
    $parts = $line -split "`t", 2
    if ($parts.Length -lt 2) { continue }
    $src = $parts[0]
    $dsts = $parts[1] -split '\|'
    $img = $null; $bmp = $null; $g = $null; $ms = $null
    try {
        $img = [System.Drawing.Image]::FromFile($src)
        $w = $img.Width; $h = $img.Height
        if ($w -gt 256 -or $h -gt 256) {
            if ($w -ge $h) { $nw = 256; $nh = [Math]::Max(1, [int][Math]::Round($h * 256.0 / $w)) }
            else { $nh = 256; $nw = [Math]::Max(1, [int][Math]::Round($w * 256.0 / $h)) }
        } else { $nw = $w; $nh = $h }
        $bmp = New-Object System.Drawing.Bitmap($nw, $nh, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
        $g = [System.Drawing.Graphics]::FromImage($bmp)
        $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
        $g.SmoothingMode = [System.Drawing.Drawing2D.SmoothingMode]::HighQuality
        $g.PixelOffsetMode = [System.Drawing.Drawing2D.PixelOffsetMode]::HighQuality
        $g.CompositingQuality = [System.Drawing.Drawing2D.CompositingQuality]::HighQuality
        $g.DrawImage($img, 0, 0, $nw, $nh)
        $ms = New-Object System.IO.MemoryStream
        $bmp.Save($ms, $enc, $ep)
        $bytes = $ms.ToArray()
        foreach ($d in $dsts) {
            [System.IO.File]::WriteAllBytes($d, $bytes)
            $ok++
        }
    } catch {
        $fail += $dsts.Length
    } finally {
        if ($g) { $g.Dispose() }
        if ($bmp) { $bmp.Dispose() }
        if ($img) { $img.Dispose() }
        if ($ms) { $ms.Dispose() }
    }
    if (($n % 100) -eq 0 -or $n -eq $lines.Length) {
        Write-Host "   Conversion JPEG: $n/$($lines.Length) | OK=$ok | Fallos=$fail"
    }
}
""")
    ps_exe = "/c/Windows/System32/WindowsPowerShell/v1.0/powershell.exe"
    if not os.path.exists(ps_exe):
        ps_exe = shutil.which("powershell.exe") or "powershell.exe"
    print(f">> 2/2 Convirtiendo {len(jobs)} imagenes a 256x256 JPEG con Windows System.Drawing...")
    subprocess.run([ps_exe, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", win_path(ps1_file), win_path(jobs_file)], check=True)
    os.remove(jobs_file)
    os.remove(ps1_file)

shutil.rmtree(TMP_DIR, ignore_errors=True)
total_jpgs = sum(1 for fn in os.listdir(COVERS_DIR) if fn.endswith(".jpg"))
with open(os.path.join(OUT_DIR, "manifest.txt"), "w", encoding="utf-8") as f:
    f.write(f"v1\ncount={total_jpgs}\n")
print(f"LISTO en {OUT_DIR}: manifest.txt + {total_jpgs} portadas JPEG.")
