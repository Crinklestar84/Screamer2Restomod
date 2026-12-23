# cards.ps1 -Set S1|SR -Out <dir> [-Plates]
# The signs of the bonus tracks (Arcade / Time Attack track lists and results screens), all drawn here: nothing of the
# games in them. card_frame_k.bmp: arched cap with an emblem and the name plate, the picture area left transparent:
# s2install fills it on the player's PC with a view of the track made from the player's own CD. -Plates: plate_k.bmp,
# the title plates of the results screens. 32-bit BMP with alpha, 3x the game's pixels.
param([string]$Out, [string]$Set = 'S1', [switch]$Plates)   # -Set SR: the Screamer Rally cards (2026-12-21)
Add-Type -AssemblyName System.Drawing
$S = 3; $W = 182 * $S; $H = 278 * $S; $signH = 88 * $S
$tracks = @(
  @{ name = 'PALM TOWN';       plate = '#127a7e'; plate2 = '#0b4f52'; ink = '#ffd23a'; cap = '#f2c14e'; emb = 'palm' },
  @{ name = 'LAKE VALLEY';     plate = '#2f6b3a'; plate2 = '#1c4423'; ink = '#f4f1e6'; cap = '#8fc1e3'; emb = 'lake' },
  @{ name = 'LINDBURG';        plate = '#7a1f2b'; plate2 = '#4a1018'; ink = '#e8c25a'; cap = '#d9cfb8'; emb = 'castle' },
  @{ name = 'PALM TOWN NIGHT'; plate = '#1d1846'; plate2 = '#0d0a26'; ink = '#ff5fd2'; cap = '#3a3478'; emb = 'moon' },
  @{ name = 'SUNBEACH HILL';   plate = '#e0702a'; plate2 = '#9c4310'; ink = '#fff4d6'; cap = '#ffd45c'; emb = 'sun' },
  @{ name = 'SANDROCK';        plate = '#b5653a'; plate2 = '#74391b'; ink = '#fbe7b5'; cap = '#e9c48a'; emb = 'mesa' }
)
$year = '95'; $badge = 'S1'; $badgeCol = '#d01818'
if ($Set -eq 'SR') {
  $year = '97'; $badge = 'SR'; $badgeCol = '#1660c8'
  $tracks = @(
    @{ name = 'WALES';   plate = '#1f6b34'; plate2 = '#0f4220'; ink = '#f4f1e6'; cap = '#d9e8c8'; emb = 'castle' },
    @{ name = 'SWEDEN';  plate = '#1b4f9c'; plate2 = '#0e2f63'; ink = '#ffd23a'; cap = '#e8f2fb'; emb = 'pine' },
    @{ name = 'CHINA';   plate = '#b3191f'; plate2 = '#700c10'; ink = '#ffd23a'; cap = '#f2d27a'; emb = 'pagoda' },
    @{ name = 'CANADA';  plate = '#c8102e'; plate2 = '#7e0a1c'; ink = '#ffffff'; cap = '#f4f4f4'; emb = 'pine' },
    @{ name = 'ITALY';   plate = '#1f7a3e'; plate2 = '#114a25'; ink = '#ffffff'; cap = '#f2e3c4'; emb = 'sun' },
    @{ name = 'ARIZONA'; plate = '#b5653a'; plate2 = '#74391b'; ink = '#fbe7b5'; cap = '#e9c48a'; emb = 'mesa' },
    @{ name = 'STADIUM'; plate = '#2b2b33'; plate2 = '#121216'; ink = '#f2f2f2'; cap = '#c9c9d1'; emb = 'flag' }
  )
}
function C([string]$h) { [System.Drawing.ColorTranslator]::FromHtml($h) }
function P([double]$x, [double]$y) { New-Object System.Drawing.PointF([single]($x * $S), [single]($y * $S)) }
function Emblem($g, [string]$kind, [double]$cx, [double]$cy) {
  # drawn in game pixels around (cx, cy), about 40 x 26
  $dark = New-Object System.Drawing.SolidBrush (C '#1b1b1b')
  switch ($kind) {
    'palm' {
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#ff9a3c')), [single](($cx + 4) * $S), [single](($cy - 12) * $S), [single](14 * $S), [single](14 * $S))
      $pen = New-Object System.Drawing.Pen((C '#3b2a14'), [single](2.6 * $S)); $g.DrawBezier($pen, (P ($cx - 3) ($cy + 13)), (P ($cx - 1) ($cy + 4)), (P ($cx - 4) ($cy - 4)), (P ($cx - 2) ($cy - 9)))
      $leaf = New-Object System.Drawing.SolidBrush (C '#1f6b2a')
      foreach ($a in @(-150, -115, -70, -30, 10)) { $r = $a * [math]::PI / 180
        $tip = P ($cx - 2 + 13 * [math]::Cos($r)) ($cy - 9 + 9 * [math]::Sin($r) + 3)
        $g.FillPolygon($leaf, [System.Drawing.PointF[]]@((P ($cx - 2) ($cy - 10)), (P ($cx - 2 + 7 * [math]::Cos($r - 0.35)) ($cy - 9 + 6 * [math]::Sin($r - 0.35))), $tip, (P ($cx - 2 + 7 * [math]::Cos($r + 0.35)) ($cy - 8 + 6 * [math]::Sin($r + 0.35))))) }
    }
    'lake' {
      $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#4b5a6b')), [System.Drawing.PointF[]]@((P ($cx - 18) ($cy + 6)), (P ($cx - 6) ($cy - 11)), (P ($cx + 3) ($cy + 1)), (P ($cx + 9) ($cy - 6)), (P ($cx + 19) ($cy + 6))))
      $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#ffffff')), [System.Drawing.PointF[]]@((P ($cx - 9.5) ($cy - 6)), (P ($cx - 6) ($cy - 11)), (P ($cx - 2.5) ($cy - 6)), (P ($cx - 6) ($cy - 4.5))))
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#2a7fc0')), [single](($cx - 17) * $S), [single](($cy + 4) * $S), [single](34 * $S), [single](8 * $S))
      $pen = New-Object System.Drawing.Pen((C '#cfe8ff'), [single](0.8 * $S)); $g.DrawLine($pen, (P ($cx - 9) ($cy + 8)), (P ($cx + 1) ($cy + 8))); $g.DrawLine($pen, (P ($cx + 4) ($cy + 9.5)), (P ($cx + 11) ($cy + 9.5)))
    }
    'castle' {
      $stone = New-Object System.Drawing.SolidBrush (C '#5a4a3e')
      $g.FillRectangle($stone, [single](($cx - 14) * $S), [single](($cy - 2) * $S), [single](28 * $S), [single](14 * $S))
      $g.FillRectangle($stone, [single](($cx - 5) * $S), [single](($cy - 12) * $S), [single](10 * $S), [single](12 * $S))
      foreach ($i in 0..4) { $g.FillRectangle($stone, [single](($cx - 14 + 6 * $i) * $S), [single](($cy - 5) * $S), [single](3.5 * $S), [single](3.5 * $S)) }
      $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#7a1f2b')), [System.Drawing.PointF[]]@((P ($cx - 6.5) ($cy - 12)), (P $cx ($cy - 19)), (P ($cx + 6.5) ($cy - 12))))
      $g.FillRectangle($dark, [single](($cx - 2.5) * $S), [single](($cy + 5) * $S), [single](5 * $S), [single](7 * $S))
      $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#ffd75a')), [single](($cx - 1.5) * $S), [single](($cy - 9) * $S), [single](3 * $S), [single](3.5 * $S))
    }
    'moon' {
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#fff3b0')), [single](($cx + 3) * $S), [single](($cy - 13) * $S), [single](14 * $S), [single](14 * $S))
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#3a3478')), [single](($cx + 7) * $S), [single](($cy - 15) * $S), [single](13 * $S), [single](13 * $S))
      foreach ($st in @(@(-15, -10), @(-9, -14), @(-18, -2), @(18, -2))) { $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#ffffff')), [single](($cx + $st[0]) * $S), [single](($cy + $st[1]) * $S), [single](1.6 * $S), [single](1.6 * $S)) }
      $pen = New-Object System.Drawing.Pen((C '#0a0820'), [single](2.4 * $S)); $g.DrawBezier($pen, (P ($cx - 6) ($cy + 13)), (P ($cx - 4) ($cy + 4)), (P ($cx - 7) ($cy - 3)), (P ($cx - 5) ($cy - 7)))
      $leaf = New-Object System.Drawing.SolidBrush (C '#0a0820')
      foreach ($a in @(-150, -110, -65, -25)) { $r = $a * [math]::PI / 180
        $g.FillPolygon($leaf, [System.Drawing.PointF[]]@((P ($cx - 5) ($cy - 8)), (P ($cx - 5 + 6 * [math]::Cos($r - 0.4)) ($cy - 7 + 5 * [math]::Sin($r - 0.4))), (P ($cx - 5 + 12 * [math]::Cos($r)) ($cy - 5 + 8 * [math]::Sin($r))), (P ($cx - 5 + 6 * [math]::Cos($r + 0.4)) ($cy - 6 + 5 * [math]::Sin($r + 0.4))))) }
      $neon = New-Object System.Drawing.Pen((C '#ff5fd2'), [single](1.2 * $S)); $g.DrawLine($neon, (P ($cx - 18) ($cy + 12)), (P ($cx + 18) ($cy + 12)))
    }
    'sun' {
      $sunB = New-Object System.Drawing.SolidBrush (C '#ff6a1a')
      $pen = New-Object System.Drawing.Pen((C '#ff6a1a'), [single](1.4 * $S))
      foreach ($a in 0..8) { $r = (180 + $a * 22.5) * [math]::PI / 180; $g.DrawLine($pen, (P ($cx + 10 * [math]::Cos($r)) ($cy + 4 + 10 * [math]::Sin($r))), (P ($cx + 16 * [math]::Cos($r)) ($cy + 4 + 16 * [math]::Sin($r)))) }
      $g.FillPie($sunB, [single](($cx - 8) * $S), [single](($cy - 4) * $S), [single](16 * $S), [single](16 * $S), 180, 180)
      $wave = New-Object System.Drawing.Pen((C '#1f74c7'), [single](2 * $S))
      foreach ($k in 0..1) { $yy = $cy + 6 + 4 * $k; $g.DrawBezier($wave, (P ($cx - 18) $yy), (P ($cx - 9) ($yy - 3)), (P ($cx - 3) ($yy + 3)), (P ($cx + 4) $yy)); $g.DrawBezier($wave, (P ($cx + 4) $yy), (P ($cx + 9) ($yy - 3)), (P ($cx + 14) ($yy + 3)), (P ($cx + 18) $yy)) }
    }
    'pine' {
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#ffffff')), [single](($cx - 19) * $S), [single](($cy + 6) * $S), [single](38 * $S), [single](7 * $S))
      foreach ($dx in @(-9, 2, 11)) { $h = if ($dx -eq 2) { 24 } else { 17 }
        $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#1d5a2c')), [System.Drawing.PointF[]]@((P ($cx + $dx - 6) ($cy + 9)), (P ($cx + $dx) ($cy + 9 - $h)), (P ($cx + $dx + 6) ($cy + 9))))
        $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#4a2f1a')), [single](($cx + $dx - 1) * $S), [single](($cy + 8) * $S), [single](2 * $S), [single](3 * $S)) }
    }
    'pagoda' {
      $red = New-Object System.Drawing.SolidBrush (C '#8e1015'); $dk = New-Object System.Drawing.SolidBrush (C '#2a1a10')
      foreach ($k in 0..2) { $w = 18 - 4 * $k; $y = $cy + 6 - 7 * $k
        $g.FillPolygon($dk, [System.Drawing.PointF[]]@((P ($cx - $w - 3) ($y - 1)), (P ($cx - $w + 2) ($y - 4)), (P ($cx + $w - 2) ($y - 4)), (P ($cx + $w + 3) ($y - 1))))
        $g.FillRectangle($red, [single](($cx - $w + 4) * $S), [single](($y - 1) * $S), [single](2 * ($w - 4) * $S), [single](5 * $S)) }
      $g.FillRectangle($dk, [single](($cx - 0.8) * $S), [single](($cy - 19) * $S), [single](1.6 * $S), [single](5 * $S))
    }
    'flag' {
      $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#3a3a3a')), [single](($cx - 12) * $S), [single](($cy - 14) * $S), [single](1.8 * $S), [single](26 * $S))
      for ($r = 0; $r -lt 4; $r++) { for ($q = 0; $q -lt 6; $q++) { $col = if ((($r + $q) % 2) -eq 0) { '#111111' } else { '#ffffff' }
        $g.FillRectangle((New-Object System.Drawing.SolidBrush (C $col)), [single](($cx - 10 + 4 * $q) * $S), [single](($cy - 14 + 4 * $r + [math]::Sin($q) * 1.2) * $S), [single](4 * $S), [single](4 * $S)) } }
    }
    'mesa' {
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C '#fff0b8')), [single](($cx + 6) * $S), [single](($cy - 14) * $S), [single](9 * $S), [single](9 * $S))
      $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#9a4a26')), [System.Drawing.PointF[]]@((P ($cx - 19) ($cy + 10)), (P ($cx - 15) ($cy - 4)), (P ($cx - 3) ($cy - 4)), (P ($cx + 1) ($cy + 10))))
      $g.FillPolygon((New-Object System.Drawing.SolidBrush (C '#c0673a')), [System.Drawing.PointF[]]@((P ($cx - 2) ($cy + 10)), (P ($cx + 2) ($cy + 1)), (P ($cx + 12) ($cy + 1)), (P ($cx + 19) ($cy + 10))))
      $cac = New-Object System.Drawing.SolidBrush (C '#2e6b34')
      $g.FillRectangle($cac, [single](($cx + 3) * $S), [single](($cy - 8) * $S), [single](3 * $S), [single](18 * $S))
      $g.FillRectangle($cac, [single](($cx - 1) * $S), [single](($cy - 3) * $S), [single](2.5 * $S), [single](6 * $S)); $g.FillRectangle($cac, [single](($cx - 1) * $S), [single](($cy + 1) * $S), [single](5 * $S), [single](2.2 * $S))
      $g.FillRectangle($cac, [single](($cx + 7.5) * $S), [single](($cy - 5) * $S), [single](2.5 * $S), [single](6 * $S)); $g.FillRectangle($cac, [single](($cx + 5) * $S), [single](($cy - 0.5) * $S), [single](5 * $S), [single](2.2 * $S))
    }
  }
}
if ($Plates) {
  # -Plates: the results screens' title plates (phys_c.c s1x_plate): plate_k.bmp, 288 x 120 game pixels (the
  # size of the game's own sprite 0x27 + track), an arched cap with the emblem over the name plate.
  New-Item -ItemType Directory -Force $Out | Out-Null
  $W = 288 * $S; $H = 120 * $S
  function CapPath([double]$d) {   # the cap: a flat band and the arch over its middle, d = inset
    $p = New-Object System.Drawing.Drawing2D.GraphicsPath; $p.FillMode = 'Winding'
    $p.AddRectangle((New-Object System.Drawing.RectangleF([single]($d * $S), [single]((36 + $d) * $S), [single]((288 - 2 * $d) * $S), [single]((32 - $d) * $S))))
    $q = New-Object System.Drawing.Drawing2D.GraphicsPath; $q.AddArc([single]((44 + $d) * $S), [single]($d * $S), [single]((200 - 2 * $d) * $S), [single]((132 - 2 * $d) * $S), 180, 180); $q.CloseFigure()
    $p.AddPath($q, $false); return $p
  }
  for ($i = 0; $i -lt $tracks.Count; $i++) {
    $t = $tracks[$i]
    $bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $g = [System.Drawing.Graphics]::FromImage($bmp); $g.SmoothingMode = 'AntiAlias'; $g.TextRenderingHint = 'AntiAliasGridFit'
    $g.Clear([System.Drawing.Color]::Transparent)
    $g.FillPath((New-Object System.Drawing.SolidBrush (C '#0c0c14')), (CapPath 0))
    $g.FillPath((New-Object System.Drawing.SolidBrush (C $t.plate)), (CapPath 1.2))
    $g.FillPath((New-Object System.Drawing.SolidBrush (C '#f4f1ea')), (CapPath 5))
    $g.FillPath((New-Object System.Drawing.SolidBrush (C $t.cap)), (CapPath 6.5))
    $st = $g.Save(); $g.TranslateTransform([single](144 * $S), [single](37 * $S)); $g.ScaleTransform(1.7, 1.7); Emblem $g $t.emb 0 0; $g.Restore($st)
    $fmt = New-Object System.Drawing.StringFormat; $fmt.Alignment = 'Center'; $fmt.LineAlignment = 'Center'; $fmt.FormatFlags = 'NoWrap'
    # left the game's badge, right its year
    $bf = New-Object System.Drawing.Font('Arial Black', [single](11 * $S), [System.Drawing.FontStyle]::Regular, [System.Drawing.GraphicsUnit]::Pixel)
    foreach ($b in @(@(74, $badge, $badgeCol), @(214, $year, '#1b1b1b'))) {
      $r = New-Object System.Drawing.RectangleF([single](($b[0] - 14) * $S), [single](35 * $S), [single](28 * $S), [single](28 * $S))
      $g.FillEllipse((New-Object System.Drawing.SolidBrush (C $b[2])), $r); $g.DrawString($b[1], $bf, [System.Drawing.Brushes]::White, $r, $fmt) }
    $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#0c0c14')), 0, [single](66 * $S), [single]$W, [single](54 * $S))
    $inner = New-Object System.Drawing.RectangleF([single](1.5 * $S), [single](68 * $S), [single](285 * $S), [single](50.5 * $S))
    $g.FillRectangle((New-Object System.Drawing.Drawing2D.LinearGradientBrush($inner, (C $t.plate), (C $t.plate2), [single]90)), $inner)
    # the name between two stars, as big as fits, with a dark edge
    $path = New-Object System.Drawing.Drawing2D.GraphicsPath
    $path.AddString($t.name, (New-Object System.Drawing.FontFamily('Bookman Old Style')), 1, [single](44 * $S), (New-Object System.Drawing.PointF(0, 0)), (New-Object System.Drawing.StringFormat))
    $bb = $path.GetBounds(); $sx = [Math]::Min(1.0, 218.0 * $S / $bb.Width); $sy = [Math]::Max($sx, 0.8) * [Math]::Min(1.0, 36.0 * $S / $bb.Height)
    $m = New-Object System.Drawing.Drawing2D.Matrix; $m.Translate([single](144 * $S), [single](93 * $S)); $m.Scale([single]$sx, [single]$sy); $m.Translate([single](-$bb.X - $bb.Width / 2), [single](-$bb.Y - $bb.Height / 2)); $path.Transform($m)
    foreach ($cx in @(17, 271)) { $pts = @(); for ($k = 0; $k -lt 10; $k++) { $a = -[Math]::PI / 2 + $k * [Math]::PI / 5; $rr = 9.0; if ($k % 2) { $rr = 3.8 }; $pts += (P ($cx + $rr * [Math]::Cos($a)) (94 + $rr * [Math]::Sin($a))) }
      $path.AddPolygon([System.Drawing.PointF[]]$pts) }
    $sh = $path.Clone(); $ms2 = New-Object System.Drawing.Drawing2D.Matrix; $ms2.Translate([single](1.6 * $S), [single](1.6 * $S)); $sh.Transform($ms2)
    $g.FillPath([System.Drawing.Brushes]::Black, $sh); $g.FillPath((New-Object System.Drawing.SolidBrush (C $t.ink)), $path)
    $g.Dispose()
    $f = Join-Path $Out ("plate_{0}.bmp" -f ($i + 1))
    $data = $bmp.LockBits((New-Object System.Drawing.Rectangle(0, 0, $W, $H)), 'ReadOnly', [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
    $ms = New-Object System.IO.MemoryStream; $bw = New-Object System.IO.BinaryWriter($ms)
    $bw.Write([byte[]](0x42, 0x4D)); $bw.Write([uint32](54 + $W * $H * 4)); $bw.Write([uint32]0); $bw.Write([uint32]54); $bw.Write([uint32]40); $bw.Write([int32]$W); $bw.Write([int32]$H); $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]0); $bw.Write([uint32]($W * $H * 4)); $bw.Write([int32]2835); $bw.Write([int32]2835); $bw.Write([uint32]0); $bw.Write([uint32]0)
    $row = New-Object byte[] ($W * 4)
    for ($y = $H - 1; $y -ge 0; $y--) { [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $row, 0, $W * 4); $bw.Write($row) }
    $bmp.UnlockBits($data); [System.IO.File]::WriteAllBytes($f, $ms.ToArray()); $bmp.Dispose()
    "wrote $f"
  }
  return
}
New-Item -ItemType Directory -Force $Out | Out-Null
for ($i = 0; $i -lt $tracks.Count; $i++) {
  $t = $tracks[$i]
  $bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $g = [System.Drawing.Graphics]::FromImage($bmp); $g.SmoothingMode = 'AntiAlias'; $g.TextRenderingHint = 'AntiAliasGridFit'; $g.InterpolationMode = 'HighQualityBicubic'
  $g.Clear([System.Drawing.Color]::Transparent)
  # the picture area stays empty
  $edge = New-Object System.Drawing.Pen((C '#0c0c14'), [single](2 * $S)); $g.DrawRectangle($edge, [single]$S, [single]($signH - 2 * $S), [single]($W - 2 * $S), [single]($H - $signH + $S))
  # the cap: an arch with the emblem, little numbers left and right (Screamer 1: 19 / 95)
  $capPath = New-Object System.Drawing.Drawing2D.GraphicsPath
  $capPath.AddArc([single](28 * $S), [single](0 * $S), [single](126 * $S), [single](68 * $S), 180, 180); $capPath.CloseFigure()
  $g.FillPath((New-Object System.Drawing.SolidBrush (C '#0c0c14')), $capPath)
  $capIn = New-Object System.Drawing.Drawing2D.GraphicsPath; $capIn.AddArc([single](31 * $S), [single](3 * $S), [single](120 * $S), [single](62 * $S), 180, 180); $capIn.CloseFigure()
  $g.FillPath((New-Object System.Drawing.SolidBrush (C $t.cap)), $capIn)
  $plateR = New-Object System.Drawing.RectangleF([single](4 * $S), [single](32 * $S), [single](174 * $S), [single](56 * $S))
  $g.FillRectangle((New-Object System.Drawing.SolidBrush (C '#0c0c14')), $plateR)
  $inner = New-Object System.Drawing.RectangleF([single](7 * $S), [single](35 * $S), [single](168 * $S), [single](50 * $S))
  $grad = New-Object System.Drawing.Drawing2D.LinearGradientBrush($inner, (C $t.plate), (C $t.plate2), [single]90)
  $g.FillRectangle($grad, $inner)
  $hl = New-Object System.Drawing.Pen((C $t.ink), [single](1.2 * $S)); $g.DrawRectangle($hl, [single](10 * $S), [single](38 * $S), [single](162 * $S), [single](44 * $S))
  Emblem $g $t.emb 91 17
  $small = New-Object System.Drawing.Font('Bookman Old Style', [single](8 * $S), [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel)
  $sb = New-Object System.Drawing.SolidBrush (C '#1b1b1b')
  $g.DrawString('19', $small, $sb, (P 50 20)); $g.DrawString($year, $small, $sb, (P 120 20))
  # the name, as big as fits
  $fs = 30.0; $font = $null
  do { $font = New-Object System.Drawing.Font('Bookman Old Style', [single]($fs * $S), [System.Drawing.FontStyle]::Bold, [System.Drawing.GraphicsUnit]::Pixel); $sz = $g.MeasureString($t.name, $font); $fs -= 1 } while (($sz.Width -gt 156 * $S -or $sz.Height -gt 36 * $S) -and $fs -gt 8)
  $fmt = New-Object System.Drawing.StringFormat; $fmt.Alignment = 'Center'; $fmt.LineAlignment = 'Center'
  $textR = New-Object System.Drawing.RectangleF([single](10 * $S), [single](38 * $S), [single](162 * $S), [single](44 * $S))
  $shadowR = New-Object System.Drawing.RectangleF([single](11.5 * $S), [single](39.5 * $S), [single](162 * $S), [single](44 * $S))
  $g.DrawString($t.name, $font, (New-Object System.Drawing.SolidBrush (C '#000000')), $shadowR, $fmt)
  $g.DrawString($t.name, $font, (New-Object System.Drawing.SolidBrush (C $t.ink)), $textR, $fmt)
  # a small "S1" badge in the corner of the picture
  $bf = New-Object System.Drawing.Font('Arial Black', [single](9 * $S), [System.Drawing.FontStyle]::Regular, [System.Drawing.GraphicsUnit]::Pixel)
  $g.FillEllipse((New-Object System.Drawing.SolidBrush (C $badgeCol)), [single](156 * $S), [single](252 * $S), [single](20 * $S), [single](20 * $S))
  $g.DrawString($badge, $bf, (New-Object System.Drawing.SolidBrush (C '#ffffff')), (New-Object System.Drawing.RectangleF([single](156 * $S), [single](252 * $S), [single](20 * $S), [single](20 * $S))), $fmt)
  $g.Dispose()
  # 32-bit BMP with alpha (bottom-up, BI_RGB; glide.c glide_card_tex keeps byte 3)
  $f = Join-Path $Out ("card_frame_{0}.bmp" -f ($i + 1))
  $ms = New-Object System.IO.MemoryStream; $bw = New-Object System.IO.BinaryWriter($ms)
  $bw.Write([byte[]][char[]]'BM'); $bw.Write([uint32](54 + $W * $H * 4)); $bw.Write([uint32]0); $bw.Write([uint32]54)
  $bw.Write([uint32]40); $bw.Write([int32]$W); $bw.Write([int32]$H); $bw.Write([uint16]1); $bw.Write([uint16]32); $bw.Write([uint32]0); $bw.Write([uint32]($W * $H * 4)); $bw.Write([int32]2835); $bw.Write([int32]2835); $bw.Write([uint32]0); $bw.Write([uint32]0)
  $rect = New-Object System.Drawing.Rectangle(0, 0, $W, $H)
  $data = $bmp.LockBits($rect, 'ReadOnly', [System.Drawing.Imaging.PixelFormat]::Format32bppArgb)
  $row = New-Object byte[] ($W * 4)
  for ($y = $H - 1; $y -ge 0; $y--) { [System.Runtime.InteropServices.Marshal]::Copy([IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $row, 0, $W * 4); $bw.Write($row) }
  $bmp.UnlockBits($data)
  [System.IO.File]::WriteAllBytes($f, $ms.ToArray())
  $bmp.Dispose()
  "wrote $f"
}
