param(
    [string]$Port = "",
    [switch]$Ble,
    [int]$WebPort = 8088,
    [int]$SshPort = 22225,
    [switch]$NoBrowser
)

$ErrorActionPreference = "Stop"
$Host.UI.RawUI.WindowTitle = "SG-Drop 免网卡互传通道"
try {
    $utf8 = New-Object System.Text.UTF8Encoding($false)
    [Console]::OutputEncoding = $utf8
    $OutputEncoding = $utf8
} catch {}

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BridgePy = Join-Path $ScriptDir "sg_serial_bridge.py"

if (-not (Test-Path $BridgePy)) {
    Write-Host "[ERR] 未找到桥接脚本: $BridgePy" -ForegroundColor Red
    Read-Host "按回车退出"
    exit 1
}

function Find-Ch343Port {
    $devices = @(Get-CimInstance Win32_PnPEntity -ErrorAction SilentlyContinue)
    $dev = $devices | Where-Object { $_.Name -match 'CH343.*\(COM(\d+)\)' } | Select-Object -First 1
    if (-not $dev) {
        $dev = $devices | Where-Object { $_.Name -match 'USB.*SERIAL.*\(COM(\d+)\)' } | Select-Object -First 1
    }
    if ($dev -and $dev.Name -match '\((COM\d+)\)') {
        return $Matches[1]
    }
    return ""
}

$useBle = [bool]$Ble
if (-not $useBle -and -not $Port) {
    $Port = Find-Ch343Port
    if (-not $Port) {
        Write-Host "[提示] 未检测到有线串口 (CH343)，将尝试使用 BLE 5.0 无线蓝牙直连 SG-DUCK。" -ForegroundColor Yellow
        $useBle = $true
    }
}

$argsList = @(
    $BridgePy, "tunnel",
    "--handshake",
    "--listen", "127.0.0.1:${WebPort}=drop",
    "--listen", "127.0.0.1:${SshPort}=ssh"
)

if ($useBle) {
    $argsList += "--ble"
    $modeLabel = "BLE 5.0 无线蓝牙"
} else {
    $argsList += @("--port", $Port, "--auto-bridge")
    $modeLabel = "有线串口 ($Port @ 921600 bps)"
}

Write-Host "============================================================" -ForegroundColor Cyan
Write-Host " SG-Drop 免网卡互传 (Zero-NIC LocalSend-like Share)" -ForegroundColor Cyan
Write-Host " 连接通道 : $modeLabel" -ForegroundColor Green
Write-Host " 互传网页 : http://127.0.0.1:$WebPort" -ForegroundColor Green
Write-Host " SSH 备用 : ssh -p $SshPort <user>@127.0.0.1" -ForegroundColor DarkGray
Write-Host "============================================================" -ForegroundColor Cyan
Write-Host "正在建立免网卡通道，就绪后将自动打开浏览器..." -ForegroundColor Yellow
Write-Host "（保持此窗口运行；按 Ctrl+C 或关闭窗口自动安全断开）" -ForegroundColor DarkGray
Write-Host ""

if (-not $NoBrowser) {
    $url = "http://127.0.0.1:$WebPort"
    $probeTries = if ($useBle) { 100 } else { 40 }
    Start-Job -ScriptBlock {
        param($p, $u, $tries)
        for ($i = 0; $i -lt $tries; $i++) {
            Start-Sleep -Milliseconds 300
            $tcp = New-Object System.Net.Sockets.TcpClient
            try {
                $ar = $tcp.BeginConnect("127.0.0.1", $p, $null, $null)
                if ($ar.AsyncWaitHandle.WaitOne(200, $false) -and $tcp.Connected) {
                    Start-Sleep -Milliseconds 300
                    Start-Process $u
                    break
                }
            } catch {} finally { $tcp.Close() }
        }
    } -ArgumentList $WebPort, $url, $probeTries | Out-Null
}

$exitCode = 0
try {
    & python @argsList
    $exitCode = if ($null -ne $LASTEXITCODE) { [int]$LASTEXITCODE } else { 0 }
} catch {
    Write-Host "[ERR] $($_.Exception.Message)" -ForegroundColor Red
    $exitCode = 1
} finally {
    Get-Job | Remove-Job -Force -ErrorAction SilentlyContinue
    if (-not $useBle -and $Port -and $exitCode -ne 0) {
        Write-Host "`n正在恢复 $Port 至 115200 控制台模式..." -ForegroundColor DarkGray
        try { & python $BridgePy ctl --port $Port stop | Out-Null } catch {}
    }
}
exit $exitCode
