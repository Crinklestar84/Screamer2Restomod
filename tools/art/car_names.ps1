# car_names.ps1 -Out <dir>
# The name ribbons of the Screamer Rally team's cars on the car screen (phys_c.c srt_name): car_name_0..4.bmp, 32-bit
# with alpha. Drawn here, nothing of the games in them.
param([string]$Out)
Add-Type -AssemblyName System.Drawing
$names = @('MOTRAIL', 'SKENDELL', 'KINO', 'SONELL', 'SHIELD')
$W = 800; $H = 170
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
for ($k = 0; $k -lt 5; $k++) {
  $b = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format32bppArgb); $g = [System.Drawing.Graphics]::FromImage($b); $g.SmoothingMode = 'AntiAlias'; $g.TextRenderingHint = 'AntiAliasGridFit'
  # a slanted red ribbon with a swallow-tail end
  $g.FillPolygon((New-Object System.Drawing.SolidBrush ([System.Drawing.Color]::FromArgb(255, 235, 0, 0))), [System.Drawing.PointF[]]@((New-Object System.Drawing.PointF(76, 9)), (New-Object System.Drawing.PointF(790, 9)), (New-Object System.Drawing.PointF(752, 92)), (New-Object System.Drawing.PointF(788, 92)), (New-Object System.Drawing.PointF(757, 162)), (New-Object System.Drawing.PointF(8, 162))))
  # condensed italic capitals: Impact, squeezed and sheared
  $path = New-Object System.Drawing.Drawing2D.GraphicsPath
  $fmt = New-Object System.Drawing.StringFormat; $fmt.Alignment = 'Center'; $fmt.LineAlignment = 'Center'; $fmt.FormatFlags = 'NoWrap'
  $path.AddString($names[$k], (New-Object System.Drawing.FontFamily('Impact')), 0, [single]118, (New-Object System.Drawing.RectangleF(-400, -60, 800, 120)), $fmt)
  $bb = $path.GetBounds(); $sx = [Math]::Min(0.92, 330.0 / $bb.Width)
  $m = New-Object System.Drawing.Drawing2D.Matrix; $m.Translate(345, 82); $m.Shear(-0.2, 0); $m.Scale([single]$sx, [single]0.95); $path.Transform($m)
  $g.FillPath([System.Drawing.Brushes]::White, $path)
  $g.Dispose(); Save-Bmp32 $b (Join-Path $Out "car_name_$k.bmp"); $b.Dispose()
}
"wrote car_name_0..4.bmp in $Out"
