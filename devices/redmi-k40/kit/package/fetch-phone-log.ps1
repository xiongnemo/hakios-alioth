#requires -Version 5.1
# 手机上保存的完整控制台日志（内核和系统各程序的；fetch-log.bat 拿到的启动程序日志只有一次运行的开头 256 KB 和最后 1 MB）：
# iOS 还开着的时候，通过局域网从手机取回最近几次启动的，存成 logs\phone-console-<时间>.zip。（2026-12-07，issue #5）
#
# 需要：
#   - 保存日志的启动：「启动-保留数据.bat -KeepLogs」（start.ps1 -Persist -KeepLogs）。手机只在保留的数据卷上存日志；
#     从内存启动或者没加 -KeepLogs 时手机上没有，这里会照实说；
#   - 这台电脑和手机在同一个网络（同一个路由器的 /24 网段）；
#   - boot\session-token.txt：这次启动时 start.ps1 写的口令（手机重启过就换了，要重新启动一次）。
# 日志里有你的 Wi-Fi 名字之类的信息：发给别人之前先看一眼。
#
# 用法：fetch-phone-log.bat [-Boots N] [-Phone IP]  （N：最近几次启动的，默认 2：这次和上一次；-Phone：手机的地址，不在网段里找）
param([int]$Boots = 2, [string]$Phone = "")
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$AppsPort = 48620

function Send-Line($stream, [string]$text) {
    $b = [Text.Encoding]::UTF8.GetBytes($text + "`n")
    $stream.Write($b, 0, $b.Length)
}

# (a line read byte by byte: a reader's buffer would take the zip's first bytes with it)
function Read-RawLine($stream) {
    $bytes = New-Object System.Collections.Generic.List[byte]
    while (($b = $stream.ReadByte()) -ge 0) {
        if ($b -eq 10) { break }
        $bytes.Add([byte]$b)
    }
    if ($b -lt 0 -and $bytes.Count -eq 0) { return $null }
    return [Text.Encoding]::UTF8.GetString($bytes.ToArray()).TrimEnd("`r")
}

$tokenFile = Join-Path $Root "boot\session-token.txt"
if (-not (Test-Path -LiteralPath $tokenFile)) {
    Write-Host "没有 boot\session-token.txt：先用 启动.bat / 启动-保留数据.bat 启动 iOS（这个包的新版 start.ps1 才会写它）。" -ForegroundColor Yellow
    exit 1
}
$token = (Get-Content -LiteralPath $tokenFile -TotalCount 1).Trim()

# 本机在默认路由那块网卡上的地址，找同一个 /24 里回 "hakios-apps 1" 的那台（start.ps1 推应用时也这样找手机）
$route = Get-NetRoute -DestinationPrefix "0.0.0.0/0" -ErrorAction SilentlyContinue |
    Sort-Object { $_.RouteMetric + $_.InterfaceMetric } | Select-Object -First 1
$addr = if ($route) {
    Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
        Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
}
if ($Phone) {
    $hosts = @($Phone)
    Write-Host "连手机：$Phone"
} else {
    if (-not $addr) { Write-Host "找不到这台电脑的局域网地址（-Phone IP 可以直接给手机的地址）。" -ForegroundColor Yellow; exit 1 }
    $o = $addr.IPAddress.Split('.')
    $hosts = @(1..254 | ForEach-Object { "$($o[0]).$($o[1]).$($o[2]).$_" } | Where-Object { $_ -ne $addr.IPAddress })
    Write-Host "在 $($o[0]).$($o[1]).$($o[2]).0/24 里找手机…"
}
$tries = foreach ($h in $hosts) {
    $c = New-Object System.Net.Sockets.TcpClient
    @{ Host = $h; Client = $c; Task = $c.ConnectAsync($h, $AppsPort) }
}
try { [void][Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($tries | ForEach-Object { $_.Task }), 2000) } catch { }
$client = $null; $stream = $null
foreach ($t in $tries) {
    if (-not $client -and $t.Task.Status -eq 'RanToCompletion' -and $t.Client.Connected) {
        try {
            $t.Client.ReceiveTimeout = 3000
            $s = $t.Client.GetStream()
            if ((Read-RawLine $s) -eq "hakios-apps 1") { $client = $t.Client; $stream = $s; Write-Host "手机：$($t.Host)"; continue }
        } catch { }
    }
    $t.Client.Close()
}
if (-not $client) {
    Write-Host "网络里没找到手机：iOS 还开着吗？连上 Wi-Fi 了吗？和这台电脑在同一个网络吗？" -ForegroundColor Yellow
    exit 1
}
$code = 1
try {
    $client.ReceiveTimeout = 600000
    Send-Line $stream "TOKEN $token"
    if ((Read-RawLine $stream) -ne "OK") { throw "手机不认口令：手机重启过了？用 启动.bat 再启动一次，再取" }
    Send-Line $stream "LOGS $Boots"
    $size = -1
    while (($line = Read-RawLine $stream) -ne $null) {
        if ($line -match '^ZIP (\d+)$') { $size = [long]$Matches[1]; break }
        if ($line -like "DONE *") { break }
        Write-Host "  $($line.TrimStart('|', ' '))" -ForegroundColor DarkGray
    }
    if ($size -lt 0) { throw "手机上没有可取的日志（原因见上面）" }
    $dir = Join-Path $Root "logs"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $target = Join-Path $dir ("phone-console-{0}.zip" -f (Get-Date -Format "yyyyMMdd-HHmmss"))
    $out = [IO.File]::Create("$target.part")
    try {
        $buf = New-Object byte[] 65536
        $left = $size
        while ($left -gt 0) {
            $n = $stream.Read($buf, 0, [int][Math]::Min([long]$buf.Length, $left))
            if ($n -le 0) { throw "传到一半连接断了" }
            $out.Write($buf, 0, $n)
            $left -= $n
        }
    } finally { $out.Dispose() }
    Move-Item -LiteralPath "$target.part" -Destination $target -Force
    Send-Line $stream "END"
    Write-Host ("取好了：logs\{0}（{1:N1} MB）。里面可能有你的 Wi-Fi 名字等信息，发给别人之前先看一眼。" -f (Split-Path -Leaf $target), ($size / 1MB)) -ForegroundColor Green
    $code = 0
} catch {
    Write-Host "没取到：$($_.Exception.Message)" -ForegroundColor Yellow
} finally { $client.Close() }
exit $code
