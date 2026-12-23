param(
    [ValidateSet("x86_64", "aarch64", "riscv64", "loongarch64")]
    [string]$Arch = "x86_64",
    [int]$HttpPort = 8080,
    [int]$FtpPort = 2121,
    [string]$Display = "sdl",
    [string]$Audio = "sdl",
    [int]$Smp = 2,
    [switch]$MultiChannel,
    [switch]$Headless
)

$ErrorActionPreference = "Stop"
$BareRoot = Split-Path -Parent $PSScriptRoot

$LanIps = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
    Where-Object { $_.IPAddress -like "192.168.*" } |
    Select-Object -ExpandProperty IPAddress

Write-Host "=========================================================" -ForegroundColor Cyan
Write-Host "  keel::bare Live Studio Launcher ($Arch)" -ForegroundColor Cyan
Write-Host "=========================================================" -ForegroundColor Cyan
foreach ($ip in $LanIps) {
    Write-Host "  Web UI: http://${ip}:${HttpPort}/" -ForegroundColor Green
    Write-Host "  FTP:    ftp://keel:baremetal@${ip}:${FtpPort}/" -ForegroundColor DarkGreen
}
Write-Host "  (bound on 0.0.0.0:${HttpPort} / 0.0.0.0:${FtpPort} to bypass Amnezia 127.0.0.1 capture)" -ForegroundColor DarkGray
Write-Host ""

function Ensure-BlankDisk([string]$Path, [int]$SizeMb = 16) {
    if (-not (Test-Path $Path)) {
        Write-Host "Creating persistent ${SizeMb} MiB disk: $Path"
        $fs = [System.IO.File]::Create($Path)
        try {
            $fs.SetLength([int64]$SizeMb * 1024 * 1024)
        } finally {
            $fs.Dispose()
        }
    }
}

$DisplayArgs = if ($Headless) { @("-display", "none") } else { @("-display", $Display) }
$AudioArgs = if ($Headless -or $Audio -eq "none") {
    @("-audiodev", "none,id=snd0")
} else {
    @("-audiodev", "${Audio},id=snd0,timer-period=1000,out.buffer-length=45000,out.frequency=48000,out.channels=2")
}
$UsbAudioMulti = if ($MultiChannel) { "on" } else { "off" }

Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class WinMmTimer {
    [DllImport("winmm.dll")]
    public static extern uint timeBeginPeriod(uint uPeriod);
    [DllImport("winmm.dll")]
    public static extern uint timeEndPeriod(uint uPeriod);
}
"@ -ErrorAction SilentlyContinue

function Invoke-QemuWithHiResTimer([string]$Exe, [string[]]$QemuArgs) {
    $timerActive = $false
    try {
        [void][WinMmTimer]::timeBeginPeriod(1)
        $timerActive = $true
    } catch {}
    try {
        & $Exe @QemuArgs
    } finally {
        if ($timerActive) {
            try { [void][WinMmTimer]::timeEndPeriod(1) } catch {}
        }
    }
}

if ($Arch -eq "x86_64") {
    $BuildDir = Join-Path $BareRoot "build-x86_64"
    $EspDir = Join-Path $BuildDir "live_esp"
    $BootEfi = Join-Path $EspDir "EFI\BOOT\BOOTX64.EFI"
    $Ovmf = "C:\Program Files\qemu\share\edk2-x86_64-code.fd"
    $Qemu = "C:\Program Files\qemu\qemu-system-x86_64.exe"
    if (-not (Test-Path $BootEfi)) {
        throw "Missing $BootEfi. Build bare/build-x86_64 first."
    }

    $NvmeImg = Join-Path $BuildDir "live_nvme.img"
    Ensure-BlankDisk $NvmeImg 16

    $Args = @(
        "-machine", "q35",
        "-cpu", "max",
        "-smp", "$Smp",
        "-m", "512M",
        "-serial", "stdio",
        "-no-reboot"
    ) + $DisplayArgs + $AudioArgs + @(
        "-drive", "if=pflash,format=raw,readonly=on,file=$Ovmf",
        "-drive", "format=raw,file=fat:rw:$EspDir",
        "-drive", "if=none,id=nvmedisk0,format=raw,file=$NvmeImg",
        "-device", "nvme,serial=KEELLIVE0,drive=nvmedisk0",
        "-device", "qemu-xhci,id=xhci0,p2=8,p3=8",
        "-device", "usb-kbd,bus=xhci0.0,port=1",
        "-device", "usb-tablet,bus=xhci0.0,port=2",
        "-device", "usb-audio,bus=xhci0.0,port=3,audiodev=snd0,multi=$UsbAudioMulti,buffer=16384",
        "-netdev", "user,id=net0,hostfwd=tcp:0.0.0.0:${HttpPort}-:8080,hostfwd=tcp:0.0.0.0:${FtpPort}-:2121",
        "-device", "e1000,netdev=net0,mac=52:54:00:12:34:57"
    )
    Invoke-QemuWithHiResTimer $Qemu $Args
} elseif ($Arch -eq "riscv64") {
    $BuildDir = Join-Path $BareRoot "build-riscv64"
    $KernelImg = Join-Path $BuildDir "keel_bare_live_rv64.img"
    $Qemu = "C:\Program Files\qemu\qemu-system-riscv64.exe"
    if (-not (Test-Path $KernelImg)) {
        throw "Missing $KernelImg. Build bare/build-riscv64 first."
    }

    $NvmeImg = Join-Path $BuildDir "live_nvme.img"
    Ensure-BlankDisk $NvmeImg 16

    $Args = @(
        "-M", "virt,aia=aplic-imsic",
        "-cpu", "rv64",
        "-smp", "$Smp",
        "-m", "1G",
        "-serial", "stdio",
        "-no-reboot",
        "-device", "ramfb",
        "-device", "virtio-rng-device"
    ) + $DisplayArgs + $AudioArgs + @(
        "-drive", "if=none,id=nvmedisk0,format=raw,file=$NvmeImg",
        "-device", "nvme,serial=KEELLIVE0,drive=nvmedisk0",
        "-device", "qemu-xhci,id=xhci0,p2=8,p3=8",
        "-device", "usb-kbd,bus=xhci0.0,port=1",
        "-device", "usb-tablet,bus=xhci0.0,port=2",
        "-device", "usb-audio,bus=xhci0.0,port=3,audiodev=snd0,multi=$UsbAudioMulti,buffer=16384",
        "-netdev", "user,id=net0,hostfwd=tcp:0.0.0.0:${HttpPort}-:8080,hostfwd=tcp:0.0.0.0:${FtpPort}-:2121",
        "-device", "e1000,netdev=net0,mac=52:54:00:12:34:57",
        "-kernel", $KernelImg
    )
    Invoke-QemuWithHiResTimer $Qemu $Args
} elseif ($Arch -eq "loongarch64") {
    $BuildDir = Join-Path $BareRoot "build-loongarch64"
    $KernelElf = Join-Path $BuildDir "keel_bare_live.elf"
    $Qemu = "C:\Program Files\qemu\qemu-system-loongarch64.exe"
    if (-not (Test-Path $KernelElf)) {
        throw "Missing $KernelElf. Build bare/build-loongarch64 first."
    }

    $NvmeImg = Join-Path $BuildDir "live_nvme.img"
    Ensure-BlankDisk $NvmeImg 16

    $Args = @(
        "-M", "virt",
        "-cpu", "la464",
        "-smp", "$Smp",
        "-m", "1G",
        "-serial", "stdio",
        "-no-reboot",
        "-device", "ramfb",
        "-device", "virtio-rng-pci,disable-legacy=on"
    ) + $DisplayArgs + $AudioArgs + @(
        "-drive", "if=none,id=nvmedisk0,format=raw,file=$NvmeImg",
        "-device", "nvme,serial=KEELLIVE0,drive=nvmedisk0",
        "-device", "qemu-xhci,id=xhci0,p2=8,p3=8",
        "-device", "usb-kbd,bus=xhci0.0,port=1",
        "-device", "usb-tablet,bus=xhci0.0,port=2",
        "-device", "usb-audio,bus=xhci0.0,port=3,audiodev=snd0,multi=$UsbAudioMulti,buffer=16384",
        "-netdev", "user,id=net0,hostfwd=tcp:0.0.0.0:${HttpPort}-:8080,hostfwd=tcp:0.0.0.0:${FtpPort}-:2121",
        "-device", "e1000,netdev=net0,mac=52:54:00:12:34:57",
        "-kernel", $KernelElf
    )
    Invoke-QemuWithHiResTimer $Qemu $Args
} else {
    $BuildDir = Join-Path $BareRoot "build-aarch64"
    $KernelImg = Join-Path $BuildDir "keel_bare_live.img"
    $Qemu = "C:\Program Files\qemu\qemu-system-aarch64.exe"
    if (-not (Test-Path $KernelImg)) {
        throw "Missing $KernelImg. Build bare/build-aarch64 first."
    }

    $NvmeImg = Join-Path $BuildDir "live_nvme.img"
    Ensure-BlankDisk $NvmeImg 16

    $Args = @(
        "-M", "virt",
        "-cpu", "cortex-a72",
        "-smp", "$Smp",
        "-m", "1G",
        "-serial", "stdio",
        "-no-reboot",
        "-device", "ramfb",
        "-device", "virtio-rng-device"
    ) + $DisplayArgs + $AudioArgs + @(
        "-drive", "if=none,id=nvmedisk0,format=raw,file=$NvmeImg",
        "-device", "nvme,serial=KEELLIVE0,drive=nvmedisk0",
        "-device", "qemu-xhci,id=xhci0,p2=8,p3=8",
        "-device", "usb-kbd,bus=xhci0.0,port=1",
        "-device", "usb-tablet,bus=xhci0.0,port=2",
        "-device", "usb-audio,bus=xhci0.0,port=3,audiodev=snd0,multi=$UsbAudioMulti,buffer=16384",
        "-netdev", "user,id=net0,hostfwd=tcp:0.0.0.0:${HttpPort}-:8080,hostfwd=tcp:0.0.0.0:${FtpPort}-:2121",
        "-device", "e1000,netdev=net0,mac=52:54:00:12:34:57",
        "-kernel", $KernelImg
    )
    Invoke-QemuWithHiResTimer $Qemu $Args
}
