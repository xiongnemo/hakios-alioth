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
param([int]$Boots = 2, [string]$Phone = "", [ValidateSet("", "zh", "en")][string]$Lang = "")
$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$AppsPort = 48620

# 提示的语言：-Lang zh|en；不写就跟着 Windows 的显示语言（和 dsu.ps1 一样）
$UseZh = if ($Lang) { $Lang -eq "zh" } else { [Globalization.CultureInfo]::CurrentUICulture.Name -like "zh*" }
function L([string]$Cn, [string]$En) {
    if ($UseZh) { return $Cn }
    return $En
}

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
    Write-Host (L "没有 boot\session-token.txt：先用 启动.bat / 启动-保留数据.bat 启动 iOS（这个包的新版 start.ps1 才会写它）。" "There is no boot\session-token.txt: start iOS with start.bat or start-keep-data.bat first (this package's start.ps1 writes it).") -ForegroundColor Yellow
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
    Write-Host (L "连手机：$Phone" "The phone: $Phone")
} else {
    if (-not $addr) { Write-Host (L "找不到这台电脑的局域网地址（-Phone IP 可以直接给手机的地址）。" "This computer's address in the local network was not found (-Phone IP gives the phone's address).") -ForegroundColor Yellow; exit 1 }
    $o = $addr.IPAddress.Split('.')
    $hosts = @(1..254 | ForEach-Object { "$($o[0]).$($o[1]).$($o[2]).$_" } | Where-Object { $_ -ne $addr.IPAddress })
    Write-Host (L "在 $($o[0]).$($o[1]).$($o[2]).0/24 里找手机…" "Looking for the phone in $($o[0]).$($o[1]).$($o[2]).0/24...")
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
            if ((Read-RawLine $s) -eq "hakios-apps 1") { $client = $t.Client; $stream = $s; Write-Host (L "手机：$($t.Host)" "The phone: $($t.Host)"); continue }
        } catch { }
    }
    $t.Client.Close()
}
if (-not $client) {
    Write-Host (L "网络里没找到手机：iOS 还开着吗？连上 Wi-Fi 了吗？和这台电脑在同一个网络吗？" "The phone was not found in the network: is iOS still running, on the Wi-Fi, in the same network as this computer?") -ForegroundColor Yellow
    exit 1
}
$code = 1
try {
    $client.ReceiveTimeout = 600000
    Send-Line $stream "TOKEN $token"
    if ((Read-RawLine $stream) -ne "OK") { throw (L "手机不认口令：手机重启过了？用 启动.bat 再启动一次，再取" "the phone does not accept the token: was it restarted? Start it again with start.bat, then fetch the log") }
    Send-Line $stream "LOGS $Boots"
    $size = -1
    while (($line = Read-RawLine $stream) -ne $null) {
        if ($line -match '^ZIP (\d+)$') { $size = [long]$Matches[1]; break }
        if ($line -like "DONE *") { break }
        Write-Host "  $($line.TrimStart('|', ' '))" -ForegroundColor DarkGray
    }
    if ($size -lt 0) { throw (L "手机上没有可取的日志（原因见上面）" "there is no log on the phone to fetch (the reason is above)") }
    $dir = Join-Path $Root "logs"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    $target = Join-Path $dir ("phone-console-{0}.zip" -f (Get-Date -Format "yyyyMMdd-HHmmss"))
    $out = [IO.File]::Create("$target.part")
    try {
        $buf = New-Object byte[] 65536
        $left = $size
        while ($left -gt 0) {
            $n = $stream.Read($buf, 0, [int][Math]::Min([long]$buf.Length, $left))
            if ($n -le 0) { throw (L "传到一半连接断了" "the connection broke half way") }
            $out.Write($buf, 0, $n)
            $left -= $n
        }
    } finally { $out.Dispose() }
    Move-Item -LiteralPath "$target.part" -Destination $target -Force
    Send-Line $stream "END"
    Write-Host ((L "取好了：logs\{0}（{1:N1} MB）。里面可能有你的 Wi-Fi 名字等信息，发给别人之前先看一眼。" "Done: logs\{0} ({1:N1} MB). It may hold the name of your Wi-Fi and the like: look at it before you pass it on.") -f (Split-Path -Leaf $target), ($size / 1MB)) -ForegroundColor Green
    $code = 0
} catch {
    Write-Host (L "没取到：$($_.Exception.Message)" "Not fetched: $($_.Exception.Message)") -ForegroundColor Yellow
} finally { $client.Close() }
exit $code
