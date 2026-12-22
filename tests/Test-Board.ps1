# Run from an x64 Visual Studio Developer shell. No board or network required.
$ErrorActionPreference = 'Stop'
if (!(Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    throw 'Open an x64 Native Tools Command Prompt for Visual Studio with C++ installed.'
}
$firmware = Join-Path (Split-Path -Parent $PSScriptRoot) 'firmware'
$main = Join-Path $firmware 'main'
$board = Join-Path $main 'boards/prechin-s3-tft-sensors'
$build = Join-Path $PSScriptRoot 'build'
New-Item -ItemType Directory -Path $build -Force | Out-Null

function Read-SourceBody([string]$Path, [string]$Marker) {
    $code = [IO.File]::ReadAllText($Path)
    $start = $code.IndexOf($Marker, [StringComparison]::Ordinal)
    if ($start -lt 0) { throw "Missing '$Marker' in $Path" }
    return $code.Substring($start)
}

# Reuse the existing screen test's embedded C++ without requiring Python.
$screen = [IO.File]::ReadAllText("$firmware/scripts/tests/test_screen_mcp_endpoint.py")
$policy = [regex]::Match($screen, "(?s)r'''(\s*#include .*?)'''")
if (!$policy.Success) { throw 'Missing screen policy fixture' }
[IO.File]::WriteAllText("$build/screen_check.cc", $policy.Groups[1].Value)

# Supply a fake clock, display, GPIO and audio channel to the real wake code.
$app = [IO.File]::ReadAllText("$main/application.cc")
$methods = foreach ($name in 'PreparePriorityWake', 'TryStartConversation', 'ContinueOpenAudioChannel',
                             'HandleToggleChatEvent', 'HandleStopListeningEvent') {
    $match = [regex]::Match($app, "(?ms)^(bool|void) Application::$name\([^\n]*\) \{.*?^\}")
    if (!$match.Success) { throw "Missing application method $name" }
    $match.Value
}
$light = @(
    Get-Content -LiteralPath "$board/config.h" -Encoding UTF8 | Where-Object { $_ -match '^#define RGB_' }
    Read-SourceBody "$board/conversation_light.h" 'namespace conversation_light {'
    Read-SourceBody "$board/conversation_light.cc" 'namespace conversation_light {'
)
$wake = Read-SourceBody "$board/vibration_reaction.cc" 'namespace {'
$fixture = [IO.File]::ReadAllText("$PSScriptRoot/wake_fixture.cpp.in")
$fixture = $fixture.Replace('@@METHODS@@', ($methods -join [Environment]::NewLine))
$fixture = $fixture.Replace('@@LIGHT@@', ($light -join [Environment]::NewLine))
[IO.File]::WriteAllText("$build/wake_check.cc", $fixture.Replace('@@WAKE@@', $wake))

function Invoke-BoardTest([string]$Name, [string[]]$Sources, [string]$Cases = '') {
    $options = @('/nologo', '/std:c++latest', '/utf-8', '/EHsc', '/W4', '/WX', '/UNDEBUG')
    $exe = Join-Path $build "$Name.exe"
    & cl.exe @options "/I$board" @Sources "/Fe:$exe"
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $Name" }
    # The breath suite requires a fresh process for each scenario.
    foreach ($case in ($Cases.Trim() -split '\s+')) {
        if ($case) { & $exe $case } else { & $exe }
        if ($LASTEXITCODE -ne 0) { throw "$Name $case failed with exit code $LASTEXITCODE" }
    }
}

Push-Location -LiteralPath $build
try {
    foreach ($test in 'sensor_policy_test', 'volume_test', 'rfid_test', 'music_policy_test') {
        Invoke-BoardTest $test "$PSScriptRoot/$test.cc"
    }
    Invoke-BoardTest screen_check "$build/screen_check.cc"
    Invoke-BoardTest wake_check "$build/wake_check.cc"
    Invoke-BoardTest breath_policy_test "$PSScriptRoot/breath_policy_test.cc" @'
rolling_baseline baseline_range_boundary unstable_baseline threshold_exact below_threshold
adaptive_rise humid_room humidity_drift
constant_high_start high_humidity_recovery slow_rise single_spike invalid_breaks_candidate
stale_breaks_candidate duplicate_and_dense_samples maximum_interval_boundary ten_second_onset_confirmation
late_onset_rejected busy_discards_candidate_and_tail busy_between_samples cooldown_requires_recovery
cooldown_minimum_30s recovery_streak_invalid clock_rollback reset_preparation calibration_replay
'@
    Write-Output 'All board policy checks passed.'
} finally {
    Pop-Location
}
