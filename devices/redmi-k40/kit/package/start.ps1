#requires -Version 5.1
# Redmi K40 / POCO F3 / Mi 11X (alioth) 上的 iOS 16：一键内存启动。不刷写、不擦除任何分区；重启手机即回到 Android。
[CmdletBinding()]
# -Back：相机 App 里「后置摄像头」用哪一颗：wide 主摄（默认）、ultra 超广角、macro 微距
# -Persist（start-keep-data.bat / 启动-保留数据.bat，可选）：系统镜像从手机上的 DSU 读入（dsu.ps1 install 装的），
#   核对过 CRC-32 才用，iOS 的数据保存在 DSU 的数据区（闪存上，未加密）；DSU 有任何不对就照常从内存启动、不带数据卷参数。
#   这种启动默认 logsave=0（控制台日志不写进数据区）；-KeepLogs 保留。
# -DryRun：不碰手机，只打印要执行的命令（手机的回答是编的），以及改好的内核参数。
# -UpdateDsu（dsu.ps1 update / 更新DSU.bat）：（2026-12-06）换了新版本的包以后，把这个包的 system.apfs 写进手机上已装好的
#   DSU（loader 的 oem dsu write：只写 system_gsi 自己的范围，写完读回比对），再核对 CRC-32，然后回到 Android，不启动 iOS。
#   iOS 的数据区不动（重装 DSU 才会清空它）。需要的 loader：12-06 以后的。
param([string]$Serial = "", [ValidateSet("wide", "ultra", "macro")][string]$Back = "wide", [switch]$TouchExit, [switch]$NoBaseband,
    [switch]$Persist, [switch]$KeepLogs, [switch]$DryRun, [switch]$UpdateDsu, [ValidateSet("", "zh", "en")][string]$Lang = "")
if ($UpdateDsu) { $Persist = $true }   # (the same checks in Android: installed, disabled, the image files there)
$Image = "alioth-boot.img"
$Payload = "run-payload.bin"
$SystemImage = "system.apfs"
$OutDir = Join-Path ([IO.Path]::GetTempPath()) ("alioth-" + [guid]::NewGuid().ToString("N"))

$ErrorActionPreference = "Stop"
$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$BootDir = Join-Path $Root "boot"
if (-not $OutDir) { $OutDir = Join-Path ([IO.Path]::GetTempPath()) ("alioth-" + [guid]::NewGuid().ToString("N")) }
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$Stamp = Get-Date -Format "HHmmss"
$Tag = "run$Stamp"

# 提示的语言：-Lang zh|en；不写就跟着 Windows 的显示语言（和 dsu.ps1 一样）
$UseZh = if ($Lang) { $Lang -eq "zh" } else { [Globalization.CultureInfo]::CurrentUICulture.Name -like "zh*" }
function L([string]$Cn, [string]$En) {
    if ($UseZh) { return $Cn }
    return $En
}

function Say([string]$Text) {
    Write-Host ""
    Write-Host "== $Text" -ForegroundColor Cyan
}

function Resolve-Input([string]$Name) {
    if ([IO.Path]::IsPathRooted($Name)) { return $Name }
    return (Join-Path $BootDir $Name)
}

# boot\settings.txt（2026-12-07，assemble 时问过、之后随时可改）：每次启动加进内核参数的设置，KEY=VALUE，空格或换行分开，
# # 后面是注释。同名的参数以这里的为准。epoch / apps_url / apps_token 由这个脚本自己管，写了也不用。
function Read-BootSettings {
    $file = Join-Path $BootDir "settings.txt"
    if (-not (Test-Path -LiteralPath $file)) { return ,@() }
    $out = New-Object System.Collections.Generic.List[string]
    foreach ($raw in [IO.File]::ReadAllLines($file, [Text.Encoding]::UTF8)) {
        $text = ($raw -replace '#.*$', '').Trim()
        foreach ($w in ($text -split '\s+' | Where-Object { $_ })) {
            if ($w -notmatch '^[A-Za-z0-9_.]+=[\x21-\x7e]*$') {
                Write-Host (L "boot\settings.txt：「$w」不是 KEY=VALUE（只能是英文字母、数字和符号，不能有空格），没用上" "boot\settings.txt: '$w' is not KEY=VALUE (letters, digits and signs only, no spaces): not used") -ForegroundColor Yellow
                continue
            }
            $key = ($w -split '=', 2)[0]
            if (@('epoch', 'apps_url', 'apps_token') -contains $key) {
                Write-Host (L "boot\settings.txt：$key 由启动脚本自己设，没用上" "boot\settings.txt: $key is set by this script itself: not used") -ForegroundColor Yellow
                continue
            }
            # (the same key twice in the file: the last one counts)
            for ($i = $out.Count - 1; $i -ge 0; $i--) { if (($out[$i] -split '=', 2)[0] -eq $key) { $out.RemoveAt($i) } }
            $out.Add($w)
        }
    }
    return ,$out.ToArray()
}

function Find-Tool([string]$Name) {
    $local = Join-Path $Root ("bin\" + $Name + ".exe")
    if ((Test-Path -LiteralPath $local) -or $DryRun) { return $local }
    throw (L "缺少启动工具：$local" "a tool is missing: $local")
}

# -DryRun：手机（adb、bootloader、loader）的回答是编的 —— 一台一切就绪的手机，好把整个流程走一遍。
# （测试回退的路：环境变量 HK_DRYRUN_FAIL=root|status|enabled|images|dsu|oldloader|verify 让那一步「失败」）
function Get-DryRunAnswer([string]$Exe, [string[]]$Arguments) {
    $line = $Arguments -join ' '
    $fail = "$env:HK_DRYRUN_FAIL"
    if ((Split-Path -Leaf $Exe) -like "adb*") {
        if ($line -eq "devices") { return "List of devices attached`nPHONE`tdevice`n" }
        if ($line -match 'getprop ro\.product\.device') { return "alioth`n" }
        if ($line -match 'getprop sys\.boot_completed') { return "1`n" }
        if ($line -match "su -c 'id -u'") {
            if ($fail -eq "root") { throw (L "命令失败 (exit 127): adb $($line):`n/system/bin/sh: su: inaccessible or not found" "the command failed (exit 127): adb $($line):`n/system/bin/sh: su: inaccessible or not found") }
            return "0`n"
        }
        if ($line -match 'gsi_tool disable') { $script:DryRunDisabled = $true; return "" }
        if ($line -match 'gsi_tool status') {
            if ($fail -eq "status") { return "normal`n" }
            if ($fail -eq "enabled" -and -not $script:DryRunDisabled) { return "installed`nenabled`n[0] dsu`ninstalled: system_gsi`ninstalled: userdata_gsi`n" }
            return "installed`ndisabled`n[0] dsu`ninstalled: system_gsi`ninstalled: userdata_gsi`n"
        }
        if ($line -match 'find /data/gsi') {
            if ($fail -eq "images") { return "" }
            return "4294967296 /data/gsi/dsu/dsu/system_gsi.img`n17179869184 /data/gsi/dsu/dsu/userdata_gsi.img`n"
        }
        if ($line -match 'reboot bootloader') { $script:DryRunInBootloader = $true }
        return ""
    }
    if ($line -eq "devices") {
        if ($script:DryRunInBootloader) { return "PHONE`tfastboot`n" }
        return ""
    }
    if ($line -match 'getvar product') { return "product: xnuloader`n" }
    if ($line -match 'oem dsu$' -and $fail -eq "dsu") { throw (L "命令失败 (exit 1): fastboot $($line):`nFAILED (remote: 'no DSU image (see oem log)')" "the command failed (exit 1): fastboot $($line):`nFAILED (remote: 'no DSU image (see oem log)')") }
    if ($line -match 'oem verify') {
        if ($fail -eq "oldloader") { throw (L "命令失败 (exit 1): fastboot $($line):`nFAILED (remote: 'no download yet')" "the command failed (exit 1): fastboot $($line):`nFAILED (remote: 'no download yet')") }
        $crc = $script:ExpectedCrc
        if ($fail -eq "verify") { $crc = 0xdeadbeef }
        return ("(bootloader) crc32 {0:x}, {1} bytes at 1c0000000, 0 ms`nOKAY [  0.000s]`n" -f $crc, $script:SystemLength)
    }
    return "OKAY [  0.000s]`n"
}

# 运行外部命令并限时；超时就杀掉，避免 fastboot 在没有设备时永远打印 "< waiting for any device >"。
function Invoke-Tool {
    param(
        [Parameter(Mandatory)][string]$Exe,
        [Parameter(Mandatory)][string[]]$Arguments,
        [int]$TimeoutSec = 30
    )
    if ($Exe -eq $Fastboot -and $Arguments[0] -ne "devices") {
        $Arguments = @("-s", $script:FastbootSerial) + $Arguments
    }
    $argLine = ($Arguments | ForEach-Object {
        if ($_ -match '[\s"]') { '"' + ($_ -replace '"', '\"') + '"' } else { $_ }
    }) -join ' '
    if ($DryRun) {
        Write-Host "  [dry run] $(Split-Path -Leaf $Exe) $argLine" -ForegroundColor DarkGray
        return (Get-DryRunAnswer $Exe $Arguments)
    }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = $argLine
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $proc = New-Object System.Diagnostics.Process
    $proc.StartInfo = $psi
    if (-not $proc.Start()) { throw (L "无法启动：$Exe" "cannot start: $Exe") }
    # 异步读走两个流，避免 WaitForExit(ms) 时管道写满导致死锁。
    $outTask = $proc.StandardOutput.ReadToEndAsync()
    $errTask = $proc.StandardError.ReadToEndAsync()
    if (-not $proc.WaitForExit($TimeoutSec * 1000)) {
        try { $proc.Kill() } catch { }
        throw (L "命令超时 ($TimeoutSec s): $(Split-Path -Leaf $Exe) $($Arguments -join ' ')" "the command took too long ($TimeoutSec s): $(Split-Path -Leaf $Exe) $($Arguments -join ' ')")
    }
    $text = "$($outTask.Result)$($errTask.Result)"
    if ($proc.ExitCode -ne 0) {
        throw (L "命令失败 (exit $($proc.ExitCode)): $(Split-Path -Leaf $Exe) $($Arguments -join ' '):`n$($text.Trim())" "the command failed (exit $($proc.ExitCode)): $(Split-Path -Leaf $Exe) $($Arguments -join ' '):`n$($text.Trim())")
    }
    return $text
}

# apps\ 里的 IPA：iOS 每次启动后，这台电脑在局域网里找到手机，把它们推过去装上（手机和电脑要在同一个网络里）。
# 只由电脑往外连手机，不需要防火墙放行。手机的数据都在内存里，重启后应用会消失，所以每次启动都重新装一遍。
# 手机那头：系统镜像里的 ipainstall -d（端口 48620），只认这次启动时放进内核命令行的口令 apps_token。
$AppsPort = 48620

function New-AppsPush {
    $dir = Join-Path $Root "apps"
    # 从小到大装：地图、工具这些小应用先装上，几百 MB 的游戏最后装（数据盘在内存里，满了也不会挤掉小应用）
    $ipas = @(Get-ChildItem -LiteralPath $dir -Filter "*.ipa" -File -ErrorAction SilentlyContinue | Sort-Object Length)
    # (2026-12-07) a token for every boot, IPAs or not: fetch-phone-log.ps1 asks the phone for its console logs with it
    # (boot\session-token.txt); without IPAs nothing is pushed
    # 本机在默认路由那块网卡上的 IPv4 地址和网段（手机连的应该就是这个网络）
    $route = Get-NetRoute -DestinationPrefix "0.0.0.0/0" -ErrorAction SilentlyContinue |
        Sort-Object { $_.RouteMetric + $_.InterfaceMetric } | Select-Object -First 1
    $addr = $null
    if ($route) {
        $addr = Get-NetIPAddress -InterfaceIndex $route.InterfaceIndex -AddressFamily IPv4 -ErrorAction SilentlyContinue |
            Where-Object { $_.IPAddress -notmatch '^(127\.|169\.254\.)' } | Select-Object -First 1
    }
    if (-not $addr) {
        if ($ipas.Count -gt 0) { Write-Host (L "apps\ 里有 IPA，但找不到这台电脑的局域网地址，这次不装。" "There are IPA files in apps\, but this computer's address in the local network was not found: they are not installed this time.") -ForegroundColor Yellow }
        return $null
    }
    # 要找的地址：本机所在的 /24（网段更大时也只找这一段，免得太慢）
    $octets = $addr.IPAddress.Split('.')
    $prefix = "$($octets[0]).$($octets[1]).$($octets[2])."
    $hosts = @(1..254 | ForEach-Object { "$prefix$_" } | Where-Object { $_ -ne $addr.IPAddress })
    $bytes = New-Object byte[] 16
    [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
    $token = -join ($bytes | ForEach-Object { $_.ToString("x2") })
    if ($ipas.Count -gt 0) {
        Write-Host (L "apps\ 里的 $($ipas.Count) 个 IPA：$(($ipas | ForEach-Object Name) -join ', ')（iOS 启动后从 $($addr.IPAddress) 推到手机上）" "$($ipas.Count) IPA file(s) in apps\: $(($ipas | ForEach-Object Name) -join ', ') (sent to the phone from $($addr.IPAddress) once iOS is up)")
    }
    return @{ Files = $ipas; Token = $token; Hosts = $hosts }
}

# 同时连每个地址的 48620 端口，回 "hakios-apps 1" 的就是手机
function Find-Phone($push) {
    $tries = foreach ($h in $push.Hosts) {
        $c = New-Object System.Net.Sockets.TcpClient
        @{ Host = $h; Client = $c; Task = $c.ConnectAsync($h, $AppsPort) }
    }
    try { [void][Threading.Tasks.Task]::WaitAll([Threading.Tasks.Task[]]@($tries | ForEach-Object { $_.Task }), 1500) } catch { }
    $found = $null
    foreach ($t in $tries) {
        if (-not $found -and $t.Task.Status -eq 'RanToCompletion' -and $t.Client.Connected) {
            try {
                $t.Client.ReceiveTimeout = 3000
                $reader = New-Object IO.StreamReader($t.Client.GetStream(), [Text.Encoding]::UTF8, $false, 4096, $true)
                if ($reader.ReadLine() -eq "hakios-apps 1") { $found = @{ Host = $t.Host; Client = $t.Client; Reader = $reader }; continue }
            } catch { }
        }
        $t.Client.Close()
    }
    return $found
}

function Send-Line($stream, [string]$text) {
    $b = [Text.Encoding]::UTF8.GetBytes($text + "`n")
    $stream.Write($b, 0, $b.Length)
}

function Send-Apps($push, [int]$TimeoutSec = 600) {
    $deadline = (Get-Date).AddSeconds($TimeoutSec)
    $phone = $null
    Write-Host (L "等手机启动、连上 Wi-Fi…" "Waiting for the phone to start and join the Wi-Fi...")
    while (-not $phone -and (Get-Date) -lt $deadline) {
        $phone = Find-Phone $push
        if (-not $phone) { Start-Sleep -Seconds 10 }
    }
    if (-not $phone) {
        Write-Host (L "等了 $([int]($TimeoutSec / 60)) 分钟没在网络里找到手机（手机连上 Wi-Fi 了吗？和电脑在同一个网络吗？），apps\ 这次没装。" "The phone was not found in the network within $([int]($TimeoutSec / 60)) minutes (is it on the Wi-Fi, in the same network as this computer?): apps\ was not installed this time.") -ForegroundColor Yellow
        Write-Host (L "也可以在手机上用「IPA 安装」App 装。" "You can also install them on the phone, with the IPA installer app.")
        return
    }
    Write-Host (L "找到手机：$($phone.Host)" "The phone: $($phone.Host)")
    $installed = 0
    try {
        $phone.Client.ReceiveTimeout = 300000
        $stream = $phone.Client.GetStream()
        Send-Line $stream "TOKEN $($push.Token)"
        if ($phone.Reader.ReadLine() -ne "OK") { throw (L "手机不认这次的口令" "the phone does not accept this start's token") }
        foreach ($f in $push.Files) {
            Write-Host ("  {0}（{1:N1} MB）…" -f $f.Name, ($f.Length / 1MB))
            Send-Line $stream "FILE $($f.Length) $($f.Name)"
            $in = [IO.File]::OpenRead($f.FullName)
            try { $in.CopyTo($stream) } finally { $in.Dispose() }
            $stream.Flush()
            while (($line = $phone.Reader.ReadLine()) -ne $null) {
                if ($line -like "DONE *") { break }
                Write-Host "    $($line.TrimStart('|', ' '))" -ForegroundColor DarkGray
            }
            if ($line -eq "DONE 1") { $installed++; Write-Host (L "    装好了" "    installed") -ForegroundColor Green }
            else { Write-Host (L "    没装上（见上面手机说的原因）" "    not installed (the phone's reason is above)") -ForegroundColor Yellow }
        }
        Send-Line $stream "END"
    } catch {
        Write-Host (L "和手机的连接出错：$($_.Exception.Message)" "The connection to the phone failed: $($_.Exception.Message)") -ForegroundColor Yellow
    } finally { $phone.Client.Close() }
    Write-Host (L "apps\ 里 $($push.Files.Count) 个 IPA 装上了 $installed 个（在主屏幕最后一页）。" "$installed of the $($push.Files.Count) IPA file(s) in apps\ installed (on the last page of the home screen).") -ForegroundColor Green
}

# -Persist ----------------------------------------------------------------------------------------------------------
# boot\system.apfs.crc32（assemble.sh 写的）："<CRC-32，十六进制> <字节数>"；loader 的 oem verify 打印的是同一个 CRC-32（zlib 的）。
# 返回 CRC（uint32），文件没有、看不懂、或字节数和 system.apfs 对不上时返回 $null。
function Read-SystemCrc([string]$Path, [long]$Length) {
    if (-not (Test-Path -LiteralPath $Path)) { return $null }
    $t = ([IO.File]::ReadAllText($Path)).Trim()
    if ($t -notmatch '^(?:crc32\s+)?([0-9a-fA-F]{1,8})(?:[,\s]+(\d+))?') { return $null }
    if ($Matches[2] -and [long]$Matches[2] -ne $Length) { return $null }
    return [Convert]::ToUInt32($Matches[1], 16)
}

# 手机上以 root 执行（su -c '...'；命令里不能有单引号）
function Invoke-Su([string]$Command, [int]$TimeoutSec = 30) {
    return (Invoke-Tool -Exe $Adb -Arguments ($devTag + @("shell", "su -c '$Command'")) -TimeoutSec $TimeoutSec).Trim()
}

# 在 Android 里确认 DSU 能用：root；gsi_tool status 是 installed + disabled（enabled 就先关掉，并说出来）；
# 两个镜像文件都还在（清过 /data 而 /metadata 还在时，记录会指向 Android 现在用着的块）。
# 返回 @{ Ok; Why; Data; DataBytes }：Data = 数据区 >= 12 GiB（再小 loader 不用它）
function Test-DsuForPersist {
    try { $id = Invoke-Su "id -u" } catch { $id = "" }
    if ($id -ne "0") { return @{ Ok = $false; Why = (L "Android 里没有 root（su）；Magisk 弹窗时请允许「Shell」" "no root (su) in Android; allow 'Shell' when Magisk asks") } }
    try { $status = Invoke-Su "gsi_tool status" 60 } catch { return @{ Ok = $false; Why = (L "gsi_tool status 出错（这个 Android 有 DSU 吗？运行「DSU状态.bat」看看）" "gsi_tool status failed (does this Android have DSU? dsu.bat status says more)") } }
    $lines = @($status -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    if ($lines -contains "running") { return @{ Ok = $false; Why = (L "Android 正运行着一个 DSU" "Android is running a DSU now") } }
    if ($lines -notcontains "installed") { return @{ Ok = $false; Why = (L "手机上没有装好的 DSU（先运行「安装DSU.bat」）" "no DSU is installed on the phone (run 'dsu.bat install' first)") } }
    if ($lines -contains "enabled") {
        Write-Host (L "DSU 被设成了「Android 下次开机时启动它」：先关掉（gsi_tool disable），不然 Android 下次开机会去启动它" "The DSU is set to be started by Android at its next boot: this is switched off now (gsi_tool disable)") -ForegroundColor Yellow
        try {
            $null = Invoke-Su "gsi_tool disable" 60
            $lines = @((Invoke-Su "gsi_tool status" 60) -split "`r?`n" | ForEach-Object { $_.Trim() } | Where-Object { $_ })
        } catch { }
    }
    if ($lines -notcontains "disabled") { return @{ Ok = $false; Why = (L "gsi_tool status 不是 installed + disabled（$($lines -join ', ')）" "gsi_tool status is not installed + disabled ($($lines -join ', '))") } }
    try { $files = Invoke-Su 'find /data/gsi/dsu -name "*_gsi.img*" -type f -exec stat -c "%s %n" {} + 2>/dev/null; true' 60 } catch { $files = "" }
    $sizes = @{}
    foreach ($l in ($files -split "`r?`n")) {
        if ($l.Trim() -match '^(\d+)\s+\S*/(system_gsi|userdata_gsi)\.img(\.\d+)?$') { $sizes[$Matches[2]] = [long]$sizes[$Matches[2]] + [long]$Matches[1] }
    }
    if (-not $sizes["system_gsi"] -or -not $sizes["userdata_gsi"]) {
        return @{ Ok = $false; Why = (L "gsid 记着一个 DSU，可是 /data/gsi/dsu 里找不到 system_gsi / userdata_gsi 的镜像文件（清过 Android 的数据？）：运行「删除DSU.bat」再重装" "gsid remembers a DSU, but the image files of system_gsi / userdata_gsi are not in /data/gsi/dsu (was Android's data erased?): run 'dsu.bat remove', then install it again") }
    }
    if ($sizes["system_gsi"] -lt $SystemLength) { return @{ Ok = $false; Why = (L "DSU 里的系统镜像比这个包的 system.apfs 小：不是用这个包装的" "the system image in the DSU is smaller than this package's system.apfs: it was not installed from this package") } }
    return @{ Ok = $true; Why = ""; Data = ($sizes["userdata_gsi"] -ge 12GB); DataBytes = $sizes["userdata_gsi"] }
}

$Adb = Find-Tool "adb"
$Fastboot = Find-Tool "fastboot"

$ImagePath = Resolve-Input $Image
$PayloadPath = Resolve-Input $Payload
$SystemPath = Resolve-Input $SystemImage

Say (L "检查启动文件" "The files")
if (-not (Test-Path -LiteralPath $ImagePath)) { throw (L "缺少 loader 镜像：$ImagePath" "the loader image is missing: $ImagePath") }
if (-not (Test-Path -LiteralPath $PayloadPath)) { throw (L "缺少载荷：$PayloadPath" "the payload is missing: $PayloadPath") }
$UseSystem = $true
if ($UseSystem -and -not (Test-Path -LiteralPath $SystemPath)) {
    throw (L "缺少系统镜像，无法启动完整 iOS：$SystemPath" "the system image is missing, iOS cannot start without it: $SystemPath")

}
if ($UseSystem) {
    Write-Host (L "镜像：$([IO.Path]::GetFileName($ImagePath)), $([IO.Path]::GetFileName($PayloadPath)), $([IO.Path]::GetFileName($SystemPath)) —— 无需下载任何固件" "Images: $([IO.Path]::GetFileName($ImagePath)), $([IO.Path]::GetFileName($PayloadPath)), $([IO.Path]::GetFileName($SystemPath)) -- nothing has to be downloaded")
} else {
    Write-Host (L "镜像：$([IO.Path]::GetFileName($ImagePath)), $([IO.Path]::GetFileName($PayloadPath)) —— 仅内核（不 stage 系统卷）" "Images: $([IO.Path]::GetFileName($ImagePath)), $([IO.Path]::GetFileName($PayloadPath)) -- the kernel only (no system volume is sent)")
}
$PersistWhy = ""
if ($Persist) {
    $SystemLength = (Get-Item -LiteralPath $SystemPath).Length
    $ExpectedCrc = Read-SystemCrc ($SystemPath + ".crc32") $SystemLength
    if ($null -eq $ExpectedCrc) {
        $PersistWhy = (L "缺少 boot\system.apfs.crc32（或者它不是这个 system.apfs 的；用新的 assemble 重新组装）：没法核对 DSU 里的系统镜像" "boot\system.apfs.crc32 is missing (or belongs to another system.apfs; assemble the package again): the system image in the DSU cannot be checked")
    } else {
        Write-Host ((L "保留数据：系统镜像从手机上的 DSU 读入，核对 CRC-32 {0:x8}" "Kept data: the system image is read from the DSU on the phone and checked, CRC-32 {0:x8}") -f $ExpectedCrc)
    }
}

Say (L "检查手机连接" "The phone")
$devicesOut = Invoke-Tool -Exe $Adb -Arguments @("devices") -TimeoutSec 30
Write-Host $devicesOut.Trim()
if (-not $Serial) {
    $serials = @($devicesOut -split "`r?`n" | Where-Object { $_ -match '\s+device\s*$' } | ForEach-Object { ($_ -split '\s+')[0] })
    # 电脑上的模拟器（emulator-*、127.0.0.1:*、localhost:*）一概不碰，连型号都不去问
    $serials = @($serials | Where-Object { $_ -notmatch '^(emulator-\d+|127\.0\.0\.1:\d+|localhost:\d+)$' })
    # 只要 alioth（模拟器等其他 adb 设备不算）
    $aliothSerials = @($serials | Where-Object {
        # alioth, or aliothin (Xiaomi Mi 11X, the same phone)
        try { (Invoke-Tool -Exe $Adb -Arguments @("-s", $_, "shell", "getprop", "ro.product.device") -TimeoutSec 10).Trim() -match '^alioth(in)?$' } catch { $false }
    })
    if ($aliothSerials.Count -ne 1) {
        throw (L "期望恰好一台 alioth（K40 / POCO F3 / Mi 11X），实际 $($aliothSerials.Count) 台（全部 adb 设备：$($serials -join ', ')）；可用 -Serial 指定。" "exactly one alioth (K40 / POCO F3 / Mi 11X) is wanted, there are $($aliothSerials.Count) (all adb devices: $($serials -join ', ')); -Serial chooses one.")
    }
    $Serial = $aliothSerials[0]
}
Write-Host "serial: $Serial"
$devTag = @("-s", $Serial)
$AndroidReady = $false
for ($i = 0; $i -lt 90; $i++) {
    try { $bootState = (Invoke-Tool -Exe $Adb -Arguments ($devTag + @("shell", "getprop", "sys.boot_completed")) -TimeoutSec 10).Trim() } catch { $bootState = "" }
    if ($bootState -eq "1") { $AndroidReady = $true; break }
    Start-Sleep -Seconds 1
}
if (-not $AndroidReady) { throw (L "Android 尚未完成启动，请进入 Android 桌面后重新运行。" "Android has not finished starting: wait for its home screen, then run this again.") }

$device = (Invoke-Tool -Exe $Adb -Arguments ($devTag + @("shell", "getprop", "ro.product.device"))).Trim()
# alioth, or aliothin (Xiaomi Mi 11X, the same phone)
if ($device -notmatch '^alioth(in)?$') { throw (L "此启动包只支持 alioth，当前设备：$device" "this package is for alioth only, this phone is: $device") }
$UseDsu = $false
$DsuData = $false
if ($Persist) {
    Say (L "检查手机上的 DSU（保留数据）" "The DSU on the phone (kept data)")
    if ($PersistWhy) {
        Write-Host (L "$PersistWhy；这次照常从内存启动，iOS 的数据不保存。" "$PersistWhy; this start is from memory as usual, iOS's data is not kept.") -ForegroundColor Yellow
    } else {
        $dsuCheck = Test-DsuForPersist
        if ($dsuCheck.Ok) {
            $UseDsu = $true
            $DsuData = $dsuCheck.Data
            if ($DsuData) {
                Write-Host ((L "DSU 已安装、已关闭（Android 不会去启动它），数据区 {0:N1} GiB" "The DSU is installed and disabled (Android will not start it), its data area has {0:N1} GiB") -f ($dsuCheck.DataBytes / 1GB))
            } else {
                Write-Host (L "DSU 已安装、已关闭；它的数据区小于 12 GiB（只装了系统镜像）：系统镜像从 DSU 读，iOS 的数据仍在内存里" "The DSU is installed and disabled; its data area is smaller than 12 GiB (only the system image was installed): the system image is read from the DSU, iOS's data stays in memory")
            }
        } else {
            Write-Host (L "$($dsuCheck.Why)；这次照常从内存启动，iOS 的数据不保存。" "$($dsuCheck.Why); this start is from memory as usual, iOS's data is not kept.") -ForegroundColor Yellow
        }
    }
}
if ((Invoke-Tool -Exe $Fastboot -Arguments @("devices")).Trim()) { throw (L "请断开其他 fastboot 设备后重新运行。" "disconnect the other fastboot devices, then run this again.") }
Say (L "进入临时启动模式" "Into the bootloader, for a start from memory")
try { Invoke-Tool -Exe $Adb -Arguments ($devTag + @("reboot", "bootloader")) -TimeoutSec 30 | Out-Null } catch { }
$fbDev = $false
for ($i = 0; $i -lt 30; $i++) {
    try { $text = Invoke-Tool -Exe $Fastboot -Arguments @("devices") -TimeoutSec 10 } catch { $text = "" }
    $connected = @($text -split "`r?`n" | Where-Object { $_ -match '\s+fastboot\s*$' } | ForEach-Object { ($_ -split '\s+')[0] })
    if ($connected.Count -gt 1) { throw (L "连接了多台 fastboot 设备。" "more than one fastboot device is connected.") }
    if ($connected.Count -eq 1) { $script:FastbootSerial = $connected[0]; $fbDev = $true; break }
    Start-Sleep -Seconds 1
}
if (-not $fbDev) { throw (L "$Serial 没有进入 bootloader（还停在 Android）；不继续等待。" "$Serial did not enter its bootloader (it is still in Android): not waited for any longer.") }

Say (L "加载启动程序（仅内存启动）" "The loader (memory only)")
$null = Invoke-Tool -Exe $Fastboot -Arguments @("boot", $ImagePath) -TimeoutSec 60
# 这个 loader 的 USB 序列号就是手机自己的（旧版 loader 叫 "xnuloader"）；两个都认，只要它报 product: xnuloader。
$BootloaderSerial = $script:FastbootSerial
$loaderUp = $false
for ($i = 0; $i -lt 40 -and -not $loaderUp; $i++) {
    foreach ($candidate in @($BootloaderSerial, "xnuloader")) {
        $script:FastbootSerial = $candidate
        try { $text = Invoke-Tool -Exe $Fastboot -Arguments @("getvar", "product") -TimeoutSec 10 } catch { $text = "" }
        if ($text -match 'product:\s*xnuloader') { $loaderUp = $true; break }
    }
    if (-not $loaderUp) { Start-Sleep -Seconds 1 }
}
if (-not $loaderUp) { throw (L "loader 没有起来（现在还是 bootloader 吗？）" "the loader did not come up (is the phone still in its bootloader?)") }
Write-Host (L "内存启动程序已就绪" "The loader is ready")

if ($UpdateDsu) {
    # （2026-12-06）新包的 system.apfs → 内存 → loader 写进 DSU 的 system_gsi（读回比对）→ 再从 DSU 读一遍核对 CRC-32 → 回 Android
    if (-not $UseDsu) { throw (L "手机上没有可以更新的 DSU（见上面的原因）：什么都没写。先「安装DSU.bat」。" "there is no DSU on the phone that could be updated (the reason is above): nothing was written. Run 'dsu.bat install' first.") }
    Say (L "把这个包的系统镜像写进手机上的 DSU（iOS 的数据区不动）" "This package's system image into the DSU on the phone (iOS's data area is left alone)")
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "ramdisk") -TimeoutSec 30
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("stage", $SystemPath) -TimeoutSec 1800
    Write-Host ((L "系统镜像已传进手机内存（{0:N1} s）" "The system image is in the phone's memory ({0:N1} s)") -f $sw.Elapsed.TotalSeconds)
    try {
        $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "dsu", "write") -TimeoutSec 900
    } catch {
        throw (L "写进 DSU 失败：$($_.Exception.Message)`n（loader 太旧时没有 oem dsu write；写到一半失败的话，DSU 里的系统镜像不完整：再运行一次「更新DSU.bat」。iOS 的数据区没有动。）" "writing into the DSU failed: $($_.Exception.Message)`n(an older loader has no oem dsu write; if it failed half way, the system image in the DSU is not complete: run 'dsu.bat update' again. iOS's data area was not touched.)")
    }
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "dsu", "load", ('{0:x}' -f $SystemLength)) -TimeoutSec 120
    $verify = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "verify") -TimeoutSec 300
    if ($verify -notmatch 'crc32\s+([0-9a-fA-F]{1,8}),\s*(\d+)\s+bytes' -or [Convert]::ToUInt32($Matches[1], 16) -ne $ExpectedCrc -or
        [long]$Matches[2] -ne $SystemLength) {
        throw (L "写完以后从 DSU 读回来核对不上（$($verify.Trim())）：再运行一次「更新DSU.bat」。" "what was read back from the DSU is not what was written ($($verify.Trim())): run 'dsu.bat update' again.")
    }
    # （2026-12-13，issue #8，@jiesenx）boot\dsu.json 原来只在「安装DSU.bat」时写，更新以后还写着装的时候的镜像。现在和
    # start.sh --update-dsu 一样：这个包的 CRC-32 和长度、SHA-256 未知（null）、更新的时间。启动时仍以 loader 的 oem verify 为准。
    $dsuJson = Join-Path $BootDir "dsu.json"
    try {
        $rec = [ordered]@{}
        if (Test-Path -LiteralPath $dsuJson) {
            $old = [IO.File]::ReadAllText($dsuJson) | ConvertFrom-Json
            foreach ($p in $old.PSObject.Properties) { $rec[$p.Name] = $p.Value }
        }
        $rec["system_apfs_crc32"] = '{0:x8}' -f $ExpectedCrc
        $rec["system_apfs_bytes"] = $SystemLength
        $rec["system_apfs_sha256"] = $null
        $rec["updated"] = (Get-Date).ToUniversalTime().ToString("yyyy-MM-ddTHH:mm:ssZ")
        [IO.File]::WriteAllText($dsuJson, ($rec | ConvertTo-Json) + "`n", (New-Object Text.UTF8Encoding($false)))
    } catch {
        Write-Host (L "boot\dsu.json 没有更新：$($_.Exception.Message)（不影响启动：启动时以 loader 的 oem verify 为准）" "boot\dsu.json was not updated: $($_.Exception.Message) (starting still works: it goes by the loader's oem verify)") -ForegroundColor Yellow
    }
    Write-Host ((L "DSU 里的系统镜像已更新并核对过（CRC-32 {0:x8}，{1:N1} s）。手机回到 Android；以后用「启动-保留数据.bat」。" "The system image in the DSU is updated and checked (CRC-32 {0:x8}, {1:N1} s). The phone goes back to Android; from now on use start-keep-data.bat.") -f $ExpectedCrc, $sw.Elapsed.TotalSeconds) -ForegroundColor Green
    try { $null = Invoke-Tool -Exe $Fastboot -Arguments @("reboot") -TimeoutSec 30 } catch { }
    exit 0
}

if ($UseDsu) {
    # loader 从 DSU 的 system_gsi 读入 system.apfs 的长度（oem dsu load，十六进制），再 oem verify 算它的 CRC-32，
    # 和这个包的 system.apfs.crc32 比。哪一步不对都回到下面照常的内存启动（不带任何数据卷参数）。
    Say (L "从 DSU 读入系统镜像（不经过 USB）" "The system image from the DSU (not over USB)")
    try {
        $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "dsu") -TimeoutSec 60
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "dsu", "load", ('{0:x}' -f $SystemLength)) -TimeoutSec 120
        $verify = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "verify") -TimeoutSec 300
        $sw.Stop()
        if ($verify -notmatch 'crc32\s+([0-9a-fA-F]{1,8}),\s*(\d+)\s+bytes') { throw (L "oem verify 没给出 CRC-32：$($verify.Trim())" "oem verify gave no CRC-32: $($verify.Trim())") }
        $gotCrc = [Convert]::ToUInt32($Matches[1], 16)
        $gotLength = [long]$Matches[2]
        if ($gotLength -ne $SystemLength -or $gotCrc -ne $ExpectedCrc) {
            throw ((L "DSU 里的系统镜像和这个包的 boot\system.apfs 不一样（CRC-32 {0:x8}，应为 {1:x8}；{2} 字节，应为 {3}）。换过新版本的包？运行「更新DSU.bat」（iOS 的数据保留）" "the system image in the DSU differs from this package's boot\system.apfs (CRC-32 {0:x8}, wanted {1:x8}; {2} bytes, wanted {3}). A newer package? Run 'dsu.bat update' (iOS's data is kept)") -f $gotCrc, $ExpectedCrc, $gotLength, $SystemLength)
        }
        Write-Host ((L "系统镜像从 DSU 读入并核对过（CRC-32 {0:x8}），{1:N1} s" "The system image was read from the DSU and checked (CRC-32 {0:x8}), {1:N1} s") -f $gotCrc, $sw.Elapsed.TotalSeconds)
    } catch {
        Write-Host (L "DSU 没用上：$($_.Exception.Message)" "The DSU is not used: $($_.Exception.Message)") -ForegroundColor Yellow
        Write-Host (L "改为照常从内存启动（通过 USB 传系统镜像）；这次 iOS 的数据不保存，手机上 DSU 里的数据不受影响。" "This start is from memory instead (the system image goes over USB); iOS's data is not kept this time, what is in the phone's DSU is not touched.") -ForegroundColor Yellow
        $UseDsu = $false
        $DsuData = $false
    }
}

if ($UseSystem -and -not $UseDsu) {
    Say (L "传输系统，请保持 USB 连接" "The system image: leave the USB cable in")
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "ramdisk") -TimeoutSec 30
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("stage", $SystemPath) -TimeoutSec 1800
    $sw.Stop()
    Write-Host ("system image staged in {0:N1} s" -f $sw.Elapsed.TotalSeconds)
} elseif (-not $UseSystem) {
    Say "no system image: the payload's ramdisk is the root"
    $null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "ramdisk", "none") -TimeoutSec 30
}

Say (L "传输内核" "The kernel")
$StagePayloadPath = $PayloadPath
if ($true) {
    # XNUP entries: name[16], uint32 length/reserved, data padded to 16 bytes.
# Rebuild only the command line; preserve the original payload for rollback.
function Update-XnuPayloadTime {
    [CmdletBinding()]
    param(
        [Parameter(Mandatory)][string]$InputPath,
        [Parameter(Mandatory)][string]$OutputPath,
        [long]$Epoch = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds(),
        [string]$CamBack = "wide",
        [string]$AppsToken = "",
        [switch]$TouchExit,
        [switch]$NoBaseband,
        # -Persist: "strip" = the data volume's arguments taken out (a RAM boot); "data" = taken out, then
        # ufs=2 ufs_write=1 dsu_newfs=1 (the DSU's image read and checked); "none" = the line as it is (start.bat)
        [ValidateSet("none", "strip", "data")][string]$Volume = "none",
        [switch]$LogSaveOff,
        # boot\settings.txt (2026-12-07): KEY=VALUE each, put on the line in place of the same key's value
        [string[]]$Settings = @()
    )
    if ($Epoch -lt 1577836800 -or $Epoch -gt 4102444800) { throw "Clock is outside 2020-2100: $Epoch" }
    if ([IO.Path]::GetFullPath($InputPath) -eq [IO.Path]::GetFullPath($OutputPath)) {
        throw "The timed payload must have a separate output path"
    }
    $data = [IO.File]::ReadAllBytes($InputPath)
    if ($data.Length -lt 32 -or [Text.Encoding]::ASCII.GetString($data, 0, 4) -ne 'XNUP' -or
        [BitConverter]::ToUInt32($data, 4) -ne $data.Length - 8) { throw 'Invalid XNUP header' }
    $body = New-Object IO.MemoryStream
    $writer = New-Object IO.BinaryWriter($body)
    $offset = 8L
    $found = $false
    $ended = $false
    try {
        while ($offset + 24 -le $data.Length) {
            $name = [Text.Encoding]::ASCII.GetString($data, [int]$offset, 16).TrimEnd([char]0)
            $length = [long][BitConverter]::ToUInt32($data, [int]$offset + 16)
            $reserved = [BitConverter]::ToUInt32($data, [int]$offset + 20)
            if (-not $name) {
                if ($length -ne 0 -or $offset + 24 -ne $data.Length) { throw 'Invalid XNUP terminator' }
                $writer.Write((New-Object byte[] 24))
                $ended = $true
                break
            }
            $padded = $length + ((16 - $length % 16) % 16)
            if ($offset + 24 + $padded -gt $data.Length) { throw "Truncated XNUP entry: $name" }
            if ($name -eq 'cmdline') {
                if ($found -or $length -eq 0 -or $data[[int]($offset + 23 + $length)] -ne 0) {
                    throw 'Invalid or duplicate XNUP command line'
                }
                $found = $true
                $line = [Text.Encoding]::UTF8.GetString($data, [int]$offset + 24, [int]$length - 1)
                $line = ([regex]::Replace($line, '(?<!\S)(epoch|cam_back|apps_url|apps_token)=\S+', '')).Trim()
                if ($NoBaseband) {
                    # (drop the baseband driver's arguments: iOS boots without the modem, to isolate a boot fault)
                    $line = ([regex]::Replace($line, '(?<!\S)(dt_baseband|mdm_step|mdm_cc|mdm_msi|mdm_irq|mdm_pon_type|mdm_gen|mdm_idle|mdm_keep)=\S+', '')).Trim()
                }
                foreach ($s in $Settings) {
                    # (the kernel takes a key's FIRST value: the line's own one goes, the setting's comes at the end)
                    $key = ($s -split '=', 2)[0]
                    $line = ([regex]::Replace($line, '(?<!\S)' + [regex]::Escape($key) + '=\S*', '') -replace '\s+', ' ').Trim()
                    $line = "$line $s"
                }
                $line = "$line epoch=$Epoch".Trim()
                if ($CamBack -ne "wide") { $line = "$line cam_back=$CamBack" }
                if ($AppsToken) { $line = "$line apps_token=$AppsToken" }
                if ($TouchExit) {
                    $line = ([regex]::Replace($line, '(?<!\S)touch_exit=\S+', '')).Trim()
                    $line = "$line touch_exit=1"
                }
                if ($Volume -ne "none") {
                    # (never var_hfs_new=1 from here: the loader adds var_hfs_new=2 itself when it has just claimed a
                    # new, zeroed data area -- dsu_newfs=1 -- so a kept volume is never made again)
                    $line = ([regex]::Replace($line, '(?<!\S)(ufs|ufs_write|var_hfs\w*|dsu_newfs)=\S+', '') -replace '\s+', ' ').Trim()
                    if ($Volume -eq "data") { $line = "$line ufs=2 ufs_write=1 dsu_newfs=1" }
                }
                if ($LogSaveOff) {
                    $line = ([regex]::Replace($line, '(?<!\S)logsave=\S+', '') -replace '\s+', ' ').Trim()
                    $line = "$line logsave=0"
                }
                $newLine = $line
                $replacement = [Text.Encoding]::UTF8.GetBytes($line + [char]0)
                # (the loader's /chosen line takes 1023 bytes, our programs read 1022 of it)
                if ($replacement.Length - 1 -gt 1022) {
                    throw (L "内核参数一共 $($replacement.Length - 1) 字节，超过 1022：删掉 boot\settings.txt 里的一些设置" "the kernel's arguments are $($replacement.Length - 1) bytes, more than 1022: take some settings out of boot\settings.txt")
                }
                $writer.Write($data, [int]$offset, 16)
                $writer.Write([uint32]$replacement.Length)
                $writer.Write([uint32]$reserved)
                $writer.Write($replacement)
                $writer.Write((New-Object byte[] ((16 - $replacement.Length % 16) % 16)))
            } else {
                $writer.Write($data, [int]$offset, [int](24 + $padded))
            }
            $offset += 24 + $padded
        }
        if (-not $found -or -not $ended) { throw 'XNUP command line or terminator missing' }
        $output = New-Object IO.MemoryStream
        $header = New-Object IO.BinaryWriter($output)
        try {
            $header.Write([uint32]0x50554e58)
            $header.Write([uint32]$body.Length)
            $header.Write($body.ToArray())
            [IO.File]::WriteAllBytes($OutputPath, $output.ToArray())
        } finally { $header.Dispose(); $output.Dispose() }
    } finally { $writer.Dispose(); $body.Dispose() }
    return $newLine
}

    $StagePayloadPath = Join-Path $OutDir "$Tag.timed-payload.bin"
    $BootEpoch = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
    $AppsPush = New-AppsPush
    $AppsToken = if ($AppsPush) { $AppsPush.Token } else { "" }
    # -Persist：先去掉行里已有的数据卷参数；只有 DSU 的镜像读入并核对过、数据区也够大，才加 ufs=2 ufs_write=1 dsu_newfs=1
    $Volume = "none"
    if ($Persist) { $Volume = "strip" }
    if ($UseDsu -and $DsuData) { $Volume = "data" }
    $BootSettings = Read-BootSettings
    $KernelLine = Update-XnuPayloadTime -InputPath $PayloadPath -OutputPath $StagePayloadPath -Epoch $BootEpoch -CamBack $Back -AppsToken $AppsToken -TouchExit:$TouchExit -NoBaseband:$NoBaseband -Volume $Volume -LogSaveOff:($Volume -eq "data" -and -not $KeepLogs) -Settings $BootSettings
    Write-Host (L "时间已与电脑同步" "The time is this computer's")
    if ($BootSettings.Count -gt 0) { Write-Host (L "设置（boot\settings.txt）：$($BootSettings -join ' ')" "Settings (boot\settings.txt): $($BootSettings -join ' ')") }
    if ($Back -ne "wide") { Write-Host (L "相机 App 的后置摄像头：$(@{ ultra = '超广角（IMX355）'; macro = '微距（S5K5E9）' }[$Back])" "The Camera app's rear camera: $(@{ ultra = 'ultra-wide (IMX355)'; macro = 'macro (S5K5E9)' }[$Back])") }
    if ($Volume -eq "data") {
        Write-Host (L "保留数据：内核参数加上 ufs=2 ufs_write=1 dsu_newfs=1（/private/var 在 DSU 的数据区上；数据区是新的时 iOS 先在上面建一个空卷）" "Kept data: ufs=2 ufs_write=1 dsu_newfs=1 added to the kernel's arguments (/private/var on the DSU's data area; iOS makes an empty volume there first when it is new)")
        if ($KeepLogs) { Write-Host (L "-KeepLogs：控制台日志照常保存在数据区里（/private/var/log/hakios，未加密）" "-KeepLogs: the console log is kept in the data area as usual (/private/var/log/hakios, not encrypted)") }
        else { Write-Host (L "logsave=0：控制台日志不写进数据区（要保留就加 -KeepLogs）" "logsave=0: the console log is not written into the data area (-KeepLogs keeps it)") }
    }
    if ($DryRun) {
        Write-Host (L "  [dry run] 内核参数：$(($KernelLine -replace 'wifi_mac=\S+', 'wifi_mac=<this phone>') -replace 'apps_token=\S+', 'apps_token=<token>')" "  [dry run] the kernel's arguments: $(($KernelLine -replace 'wifi_mac=\S+', 'wifi_mac=<this phone>') -replace 'apps_token=\S+', 'apps_token=<token>')") -ForegroundColor DarkGray
    }
}
$null = Invoke-Tool -Exe $Fastboot -Arguments @("stage", $StagePayloadPath) -TimeoutSec 300
if ($StagePayloadPath -ne $PayloadPath) { Remove-Item -LiteralPath $StagePayloadPath -Force }

Say (L "启动 iOS" "Starting iOS")
$null = Invoke-Tool -Exe $Fastboot -Arguments @("oem", "run") -TimeoutSec 30

Write-Host (L "启动命令已发送，请等待桌面出现。重启手机即可返回 Android。" "The start command is sent: wait for the home screen. Restarting the phone brings Android back.") -ForegroundColor Green
if ($Persist) {
    if ($Volume -eq "data") { Write-Host (L "这次 iOS 的数据保存在手机上 DSU 的数据区里（闪存上，未加密）。" "This time iOS's data is kept in the data area of the phone's DSU (on its storage, not encrypted).") -ForegroundColor Green }
    elseif ($UseDsu) { Write-Host (L "这次系统镜像来自 DSU；iOS 的数据在内存里，重启后不保留。" "This time the system image came from the DSU; iOS's data is in memory and gone after a restart.") -ForegroundColor Yellow }
    else { Write-Host (L "这次是照常的内存启动：iOS 的数据重启后不保留。" "This was a normal start from memory: iOS's data is gone after a restart.") -ForegroundColor Yellow }
}
if (Test-Path -LiteralPath $OutDir) { Remove-Item -LiteralPath $OutDir -Force }
if ($AppsToken -and -not $DryRun) {
    # (2026-12-07) this boot's token, for fetch-phone-log.ps1 (the console logs the phone kept); the next start replaces it
    Set-Content -LiteralPath (Join-Path $BootDir "session-token.txt") -Value $AppsToken -Encoding ascii
}
if ($AppsPush -and $AppsPush.Files.Count -gt 0 -and $DryRun) { Write-Host (L "  [dry run] apps\ 的 $($AppsPush.Files.Count) 个 IPA 不推送" "  [dry run] the $($AppsPush.Files.Count) IPA file(s) in apps\ are not sent") -ForegroundColor DarkGray }
elseif ($AppsPush -and $AppsPush.Files.Count -gt 0) {
    Say (L "安装 apps\ 里的应用（窗口先别关）" "Installing the apps in apps\ (leave this window open)")
    Send-Apps $AppsPush
}
