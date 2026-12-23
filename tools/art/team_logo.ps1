# team_logo.ps1 -Out <dir> [-Text SR -Label "SCREAMER RALLY" -Field1 #3d8bff -Field2 #082a78]
# (the Screamer 1 team, the sixth: -Text S1 -Label SCREAMER -Field1 "#ff4a3d" -Field2 "#780a08", into s1_cars)
# The Screamer Rally team's emblem on the team selection wheel (phys_c.c srt_ring): team_logo.bmp (512 x 512, 32-bit
# with alpha, a rally shield: blue and gold, a checkered flag, "SR") and team_label.bmp (the name under the wheel, white
# capitals with a dark edge like the game's). Drawn by the port, nothing of the game in them.
param([string]$Out, [string]$Text = "SR", [string]$Label = "SCREAMER RALLY", [string]$Field1 = "#3d8bff", [string]$Field2 = "#082a78")
Add-Type -AssemblyName System.Drawing
function C([string]$h, [int]$a = 255) { [System.Drawing.Color]::FromArgb($a, [System.Drawing.ColorTranslator]::FromHtml($h)) }
function Save-Bmp32($bmp, [string]$path) {
  $W = $bmp.Width; $H = $bmp.Height
  $data = $bmp.LockBits((New-Object System.Drawing.Rectangle(0, 0, $W, $H)), [System.Drawing.Imaging.ImageLockMode]::ReadOnly, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $fs = [System.IO.File]::Create($path); $bw = New-Object System.IO.BinaryWriter($fs)
  $bw.Write([byte[]](0x42, 0x4D)); $bw.Write([uint32](54 + $W * $H * 4)); $bw.Write([uint32]0); $bw.Write([uint32]54)
  $bw.Write([uint32]40); $bw.Write([int32]$W); $bw.Write([int32]$H); $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]0); $bw.Write([uint32]($W * $H * 4)); $bw.Write([int32]2835); $bw.Write([int32]2835); $bw.Write([uint32]0); $bw.Write([uint32]0)
  $row = New-Object byte[] ($W * 4)
  for ($y = $H - 1; $y -ge 0; $y--) { [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $row, 0, $W * 4); $bw.Write($row) }
  $bw.Close(); $bmp.UnlockBits($data)
}
function Shield([double]$x, [double]$y, [double]$w, [double]$h) {
  # a heater shield: flat top with rounded corners, curved sides to a point
  $p = New-Object System.Drawing.Drawing2D.GraphicsPath
  $r = $w * 0.12
  $p.AddArc([single]$x, [single]$y, [single](2 * $r), [single](2 * $r), 180, 90)
  $p.AddArc([single]($x + $w - 2 * $r), [single]$y, [single](2 * $r), [single](2 * $r), 270, 90)
  $p.AddBezier([single]($x + $w), [single]($y + $r), [single]($x + $w), [single]($y + $h * 0.62), [single]($x + $w * 0.78), [single]($y + $h * 0.86), [single]($x + $w / 2), [single]($y + $h))
  $p.AddBezier([single]($x + $w / 2), [single]($y + $h), [single]($x + $w * 0.22), [single]($y + $h * 0.86), [single]$x, [single]($y + $h * 0.62), [single]$x, [single]($y + $r))
  $p.CloseFigure(); return $p
}
$N = 512
$bmp = New-Object System.Drawing.Bitmap($N, $N, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($bmp); $g.SmoothingMode = 'AntiAlias'; $g.TextRenderingHint = 'AntiAliasGridFit'
$g.Clear([System.Drawing.Color]::Transparent)
# wings of speed lines behind the shield
foreach ($side in @(-1, 1)) {
  for ($i = 0; $i -lt 4; $i++) {
    $yy = 170 + $i * 46; $len = 150 - $i * 22
    $x0 = if ($side -lt 0) { 120 - $len } else { 392 }
    $wing = New-Object System.Drawing.Drawing2D.GraphicsPath
    if ($side -lt 0) { $wing.AddPolygon([System.Drawing.PointF[]]@((New-Object System.Drawing.PointF([single]$x0, [single]$yy)), (New-Object System.Drawing.PointF([single]140, [single]($yy - 6))), (New-Object System.Drawing.PointF([single]140, [single]($yy + 22))), (New-Object System.Drawing.PointF([single]($x0 + 26), [single]($yy + 16))))) }
    else { $wing.AddPolygon([System.Drawing.PointF[]]@((New-Object System.Drawing.PointF([single]372, [single]($yy - 6))), (New-Object System.Drawing.PointF([single]($x0 + $len), [single]$yy)), (New-Object System.Drawing.PointF([single]($x0 + $len - 26), [single]($yy + 16))), (New-Object System.Drawing.PointF([single]372, [single]($yy + 22))))) }
    $g.FillPath((New-Object System.Drawing.SolidBrush (C '#1a1208')), $wing)
    $wing2 = $wing.Clone(); $m = New-Object System.Drawing.Drawing2D.Matrix; $m.Translate(0, -3); $wing2.Transform($m)
    $g.FillPath((New-Object System.Drawing.Drawing2D.LinearGradientBrush((New-Object System.Drawing.RectangleF(0, [single]($yy - 8), 512, 34)), (C '#fff1a8'), (C '#c98a12'), [single]90)), $wing2)
  }
}
# the shield: dark edge, gold rim, blue field
$g.FillPath((New-Object System.Drawing.SolidBrush (C '#120c04')), (Shield 122 58 268 390))
$g.FillPath((New-Object System.Drawing.Drawing2D.LinearGradientBrush((New-Object System.Drawing.RectangleF(0, 60, 512, 380)), (C '#fff3b0'), (C '#b8770c'), [single]80)), (Shield 132 68 248 370))
$field = Shield 150 86 212 334
$g.FillPath((New-Object System.Drawing.Drawing2D.LinearGradientBrush((New-Object System.Drawing.RectangleF(0, 86, 512, 334)), (C $Field1), (C $Field2), [single]90)), $field)
# checkered band across the top of the field
$g.SetClip($field)
for ($r = 0; $r -lt 3; $r++) { for ($q = 0; $q -lt 12; $q++) {
  $col = if ((($r + $q) % 2) -eq 0) { '#111111' } else { '#f4f4f4' }
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C $col)), [single](150 + $q * 18), [single](104 + $r * 18), [single]18, [single]18) } }
# a light streak (gloss) over the field
$gloss = New-Object System.Drawing.Drawing2D.GraphicsPath; $gloss.AddEllipse([single]110, [single]40, [single]260, [single]200)
$g.FillPath((New-Object System.Drawing.SolidBrush (C '#ffffff' 40)), $gloss)
$g.ResetClip()
$g.DrawPath((New-Object System.Drawing.Pen((C '#120c04'), [single]5)), $field)
# "SR": italic gold capitals with a dark edge
$font = New-Object System.Drawing.Font('Arial Black', [single]150, [System.Drawing.FontStyle]::Italic, [System.Drawing.GraphicsUnit]::Pixel)
$fmt = New-Object System.Drawing.StringFormat; $fmt.Alignment = 'Center'; $fmt.LineAlignment = 'Center'; $fmt.FormatFlags = 'NoWrap'
$tp = New-Object System.Drawing.Drawing2D.GraphicsPath
$tp.AddString($Text, $font.FontFamily, [int][System.Drawing.FontStyle]::Italic, [single]128, (New-Object System.Drawing.RectangleF(100, 170, 312, 210)), $fmt)
$tpen = New-Object System.Drawing.Pen((C "#120c04"), [single]16); $tpen.LineJoin = "Round"; $g.DrawPath($tpen, $tp)
$g.FillPath((New-Object System.Drawing.Drawing2D.LinearGradientBrush((New-Object System.Drawing.RectangleF(0, 190, 512, 170)), (C '#fffbd0'), (C '#e0a018'), [single]90)), $tp)
# small star at the point
$star = New-Object System.Drawing.Drawing2D.GraphicsPath; $pts = @()
for ($i = 0; $i -lt 10; $i++) { $a = -[Math]::PI / 2 + $i * [Math]::PI / 5; $rr = if ($i % 2) { 10 } else { 24 }; $pts += New-Object System.Drawing.PointF([single](256 + $rr * [Math]::Cos($a)), [single](384 + $rr * [Math]::Sin($a))) }
$star.AddPolygon([System.Drawing.PointF[]]$pts)
$g.FillPath((New-Object System.Drawing.SolidBrush (C '#ffd84a')), $star); $g.DrawPath((New-Object System.Drawing.Pen((C '#120c04'), [single]3)), $star)
$g.Dispose()
Save-Bmp32 $bmp (Join-Path $Out 'team_logo.bmp'); $bmp.Dispose()
# the label: white capitals, dark edge (the game's team names)
$lw = 768; $lh = 96
$lb = New-Object System.Drawing.Bitmap($lw, $lh, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
$g = [System.Drawing.Graphics]::FromImage($lb); $g.SmoothingMode = 'AntiAlias'; $g.Clear([System.Drawing.Color]::Transparent)
$lp = New-Object System.Drawing.Drawing2D.GraphicsPath
$lp.AddString($Label, (New-Object System.Drawing.FontFamily('Arial Black')), 0, [single]64, (New-Object System.Drawing.RectangleF(0, 0, $lw, $lh)), $fmt)
$lpen = New-Object System.Drawing.Pen((C "#000000"), [single]10); $lpen.LineJoin = "Round"; $g.DrawPath($lpen, $lp)
$g.FillPath((New-Object System.Drawing.SolidBrush (C '#f4f4f4')), $lp)
$g.Dispose()
Save-Bmp32 $lb (Join-Path $Out 'team_label.bmp'); $lb.Dispose()
"wrote team_logo.bmp, team_label.bmp in $Out"
