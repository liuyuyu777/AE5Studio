# AE5Studio · WSL 环境一键部署（在仓库根目录执行）
#   powershell -ExecutionPolicy Bypass -File scripts\install-wsl.ps1
#
# 作用：
#   1) 确认 WSL2 里有名为 Ae5 的发行版（Ubuntu 22.04 基底）；
#      没有 Ae5 但已有 Ubuntu-22.04 时，自动 export 再 import 成 Ae5；
#   2) 调 wsl\setup.sh：在 Ae5 里装依赖（qemu-user-static / ffmpeg / python3 / ARM 交叉工具链），
#      把后端脚本、shim 源码部署到 /root/ae5/pack/work 并启动后端（17890 / 17891）。
#
# 可选参数：
#   -WslDir "D:\wsl\Ae5"   Ubuntu-22.04 导入为 Ae5 时的存放目录（默认 %LOCALAPPDATA%\AE5Studio\wsl\Ae5）
param(
    [string]$WslDir = ""
)
$ErrorActionPreference = "Continue"
$repo = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$distro = "Ae5"

function Say($m) { Write-Host $m }

$wslExe = (Get-Command wsl.exe -ErrorAction SilentlyContinue).Source
if (-not $wslExe) {
    $cand = Join-Path $env:WINDIR "System32\wsl.exe"
    if (Test-Path $cand) { $wslExe = $cand } else { throw "找不到 wsl.exe：这台电脑没有启用 WSL。请用管理员 PowerShell 执行「wsl --install --no-distribution」，重启后再运行本脚本。" }
}
if (-not $WslDir) { $WslDir = Join-Path $env:LOCALAPPDATA "AE5Studio\wsl\Ae5" }

function Probe-Distro([string]$name) {
    $out = (& $wslExe -d $name -u root bash -lc "echo AE5_DISTRO_OK" 2>&1) -join "`n"
    return ($out -match "AE5_DISTRO_OK")
}

Say "== 1/3 检查 WSL 发行版 $distro =="
if (-not (Probe-Distro $distro)) {
    if (Probe-Distro "Ubuntu-22.04") {
        Say "· 没有 $distro，但发现 Ubuntu-22.04：导出后导入为 $distro（放到 $WslDir）…"
        $tar = Join-Path ([IO.Path]::GetTempPath()) ("ae5_base_" + [Guid]::NewGuid().ToString("N").Substring(0, 8) + ".tar")
        & $wslExe --export "Ubuntu-22.04" $tar
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path $tar)) { throw "wsl --export Ubuntu-22.04 失败" }
        New-Item -ItemType Directory -Force -Path $WslDir | Out-Null
        & $wslExe --import $distro $WslDir $tar --version 2
        $rc = $LASTEXITCODE
        Remove-Item $tar -Force -ErrorAction SilentlyContinue
        if ($rc -ne 0) { throw "wsl --import $distro 失败（退出码 $rc）。可换 -WslDir 到空间更大的盘再试。" }
        if (-not (Probe-Distro $distro)) { throw "导入后仍无法进入 $distro 发行版" }
    } else {
        Say "✗ 没有找到 WSL 发行版 $distro 或 Ubuntu-22.04。"
        Say "  请先在管理员 PowerShell 执行（任选其一，然后重跑本脚本）："
        Say "    wsl --install -d Ubuntu-22.04 --name $distro --no-launch"
        Say "    wsl --install -d Ubuntu-22.04          # 装好后本脚本会自动把它导入为 $distro"
        exit 2
    }
} else {
    Say "✓ 已有 WSL 发行版 $distro"
}

Say "== 2/3 部署后端 / shim 源码并启动后端 =="
$setup = Join-Path $repo "wsl\setup.sh"
if (-not (Test-Path $setup)) { throw "缺 $setup（请在仓库根目录运行本脚本）" }
$setupWsl = ((& $wslExe -d $distro -u root bash -lc "wslpath -a '$setup'") -join "").Trim()
if (-not $setupWsl) { throw "wslpath 转换失败" }
& $wslExe -d $distro -u root bash -lc "sed -i 's/\r$//' '$setupWsl'; bash '$setupWsl'"
if ($LASTEXITCODE -ne 0) { throw "WSL 侧部署失败（看上面输出）" }

Say "== 3/3 完成 =="
Say ""
Say "WSL 后端已部署并启动（端口 17890 帧流 / 17891 控制面）。"
Say "接下来在 Windows 上运行模拟器（需要 Python 3 + Pillow）："
Say "    python -m pip install pillow"
Say "    python windows\AE5Studio.py"
Say "（或双击 windows\启动.bat；脚本运行时会自动调 wsl.exe -d $distro 找后端）"