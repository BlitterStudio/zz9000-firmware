param(
    [string]$VivadoRoot = 'D:\Xilinx\Vivado\2018.3',
    [switch]$RestartSweep
)

$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$rtl = Join-Path $repoRoot 'ZZ9000_proto.srcs\sources_1\new\audio_clock.v'
$probe = Join-Path $repoRoot 'audio_capture_probe.v'
$silence = Join-Path $repoRoot 'audio_capture_silence.v'
$bdRoot = Join-Path $repoRoot 'ZZ9000_proto\ZZ9000_proto.srcs\sources_1\bd\zz9000_ps'
$receiverSources = @(
    (Join-Path $repoRoot 'ip_repo\audio_formatter_v1_0\hdl\audio_formatter_v1_0_rfs.v'),
    (Join-Path $bdRoot 'ipshared\7590\hdl\i2s_receiver_v1_0_rfs.sv'),
    (Join-Path $bdRoot 'ip\zz9000_ps_i2s_receiver_0_0\synth\zz9000_ps_i2s_receiver_0_0.sv')
)
$transmitterSources = @(
    (Join-Path $bdRoot 'ipshared\7b03\hdl\i2s_transmitter_v1_0_rfs.sv'),
    (Join-Path $bdRoot 'ip\zz9000_ps_i2s_transmitter_0_0\synth\zz9000_ps_i2s_transmitter_0_0.sv')
)
$vivadoGlobal = Join-Path $VivadoRoot 'data\verilog\src\glbl.v'
$xvlog = Join-Path $VivadoRoot 'bin\xvlog.bat'
$xelab = Join-Path $VivadoRoot 'bin\xelab.bat'
$xsim = Join-Path $VivadoRoot 'bin\xsim.bat'
$work = Join-Path ([System.IO.Path]::GetTempPath()) (
    'zz9000-audio-clock-sim-' + [guid]::NewGuid().ToString('N')
)

foreach ($tool in @($xvlog, $xelab, $xsim)) {
    if (-not (Test-Path -LiteralPath $tool)) {
        throw "Vivado simulator tool not found: $tool"
    }
}

function Build-Bench([string]$Top, [string[]]$Sources) {
    $testbench = Join-Path $PSScriptRoot "$Top.sv"
    & $xvlog -sv $rtl @Sources $testbench $vivadoGlobal
    if ($LASTEXITCODE -ne 0) {
        throw "$Top xvlog failed with exit code $LASTEXITCODE"
    }
    & $xelab -L xpm -L unisims_ver $Top glbl -s "${Top}_sim"
    if ($LASTEXITCODE -ne 0) {
        throw "$Top xelab failed with exit code $LASTEXITCODE"
    }
}

function Invoke-Bench([string]$Top, [string]$PassText, [string]$PlusArg) {
    $arguments = @("${Top}_sim", '-runall')
    if ($PlusArg) {
        $arguments += @('--testplusarg', $PlusArg)
    }
    $output = & $xsim @arguments 2>&1
    $output | ForEach-Object { Write-Output $_ }
    $text = $output -join [Environment]::NewLine
    if ($LASTEXITCODE -ne 0 -or
        $text -match '(?m)^(Fatal|Error):' -or
        $text -notmatch [regex]::Escape($PassText)) {
        throw "$Top $PlusArg xsim failed with exit code $LASTEXITCODE"
    }
}

New-Item -ItemType Directory -Path $work | Out-Null

try {
    Push-Location $work

    if ($RestartSweep) {
        Build-Bench 'audio_clock_i2s_rx_tb' ($receiverSources + $probe + $silence)
        Invoke-Bench 'audio_clock_i2s_rx_tb' 'STEREO RX RESTART PASS' 'RESTART_SWEEP'
        # Start each replay from the same phase. The last two returns
        # straddle a silence deadline by one 25 MHz clock.
        foreach ($tick in 21822, 21875, 21876) {
            Invoke-Bench 'audio_clock_i2s_rx_tb' "RX handoff tick=$tick pairs=768" "HANDOFF_$tick"
        }
        return
    }

    Build-Bench 'audio_clock_tb' @()
    Invoke-Bench 'audio_clock_tb' 'STEREO BRIDGE PASS'

    Build-Bench 'audio_capture_probe_tb' @($probe)
    Invoke-Bench 'audio_capture_probe_tb' 'AX CAPTURE PROBE PASS'

    Build-Bench 'audio_capture_silence_tb' @($silence)
    Invoke-Bench 'audio_capture_silence_tb' 'AX CAPTURE SILENCE PASS'

    Build-Bench 'audio_clock_i2s_rx_tb' ($receiverSources + $probe + $silence)
    Invoke-Bench 'audio_clock_i2s_rx_tb' 'STEREO RX PASS'

    Build-Bench 'audio_clock_i2s_tx_tb' $transmitterSources
    Invoke-Bench 'audio_clock_i2s_tx_tb' 'STEREO TX PASS'
    Invoke-Bench 'audio_clock_i2s_tx_tb' `
        'STEREO TX late-setup negative control PASS' 'LATE_SETUP'
    Invoke-Bench 'audio_clock_i2s_tx_tb' `
        'STEREO TX missing-clock negative control PASS' 'DISCONNECT_TX_SCLK'
}
finally {
    Pop-Location
    Remove-Item -LiteralPath $work -Recurse -Force
}
