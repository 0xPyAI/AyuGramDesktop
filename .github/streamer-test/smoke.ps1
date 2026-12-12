# Test branch only. Runs the streamer mode test scenario of a Debug build in
# a disposable folder: one launch with streamer mode off, then one launch
# with streamer mode on (the first launch saves that state).

param(
	[Parameter(Mandatory = $true)][string]$Exe,
	[Parameter(Mandatory = $true)][string]$Out,
	[string]$Label = 'build'
)

$ErrorActionPreference = 'Stop'

$root = Join-Path ([IO.Path]::GetTempPath()) ('streamer-smoke-' + $Label)
if (Test-Path $root) {
	Remove-Item $root -Recurse -Force
}
$app = Join-Path $root 'app'
$work = Join-Path $app 'TelegramForcePortable'
$files = Join-Path $root 'files'
$roaming = Join-Path $root 'appdata'
$temp = Join-Path $root 'temp'
foreach ($dir in @((Join-Path $work 'tdata'), $files, $roaming, $temp, $Out)) {
	New-Item -ItemType Directory -Force -Path $dir | Out-Null
}

Copy-Item $Exe (Join-Path $app 'AyuGram.exe')
[IO.File]::WriteAllText((Join-Path $work 'testing'), 'disposable test copy')
[IO.File]::WriteAllText(
	(Join-Path $work 'tdata\experimental_options.json'),
	'{"skip-url-scheme-register": true}')
foreach ($index in 1..3) {
	$text = "# Streamer mode sample $index`n`nThis file is a sample for the reader window.`n`n- First item`n- Second item`n"
	[IO.File]::WriteAllText((Join-Path $files ('sample' + $index + '.md')), $text)
}

$item = Get-Item $Exe
$hash = (Get-FileHash $Exe -Algorithm SHA256).Hash
Write-Host ('{0}: exe sha256 {1}, {2:N0} bytes' -f $Label, $hash, $item.Length)

$env:APPDATA = $roaming
$env:TEMP = $temp
$env:TMP = $temp
$env:AYU_STREAMER_TEST_DIR = $files
$env:TDESKTOP_TEST_WATCHDOG = '200'

$results = @()
foreach ($launch in 1..2) {
	$evidence = Join-Path $root ('evidence' + $launch)
	$env:TDESKTOP_TEST_EVIDENCE_DIR = $evidence
	Write-Host ('::group::{0} launch {1}' -f $Label, $launch)
	$process = Start-Process `
		-FilePath (Join-Path $app 'AyuGram.exe') `
		-ArgumentList '-testagent', '-noupdate' `
		-WorkingDirectory $app `
		-PassThru
	$null = $process.Handle
	if (-not $process.WaitForExit(260000)) {
		Write-Host 'no exit in 260 s, the process is stopped'
		Stop-Process -Id $process.Id -Force -ErrorAction SilentlyContinue
	}
	$result = 'NO LOG'
	$log = Join-Path $evidence 'test_log.txt'
	if (Test-Path $log) {
		$name = '{0}-launch{1}-test_log.txt' -f $Label, $launch
		Copy-Item $log (Join-Path $Out $name) -Force
		$lines = @(Get-Content $log)
		$lines | ForEach-Object { Write-Host $_ }
		$line = $lines | Where-Object { $_ -like 'SCENARIO_RESULT:*' } | Select-Object -Last 1
		if ($line) {
			$result = $line
		} else {
			$result = 'NO RESULT LINE'
		}
	}
	$settings = Join-Path $work 'tdata\ayu_settings.json'
	if (Test-Path $settings) {
		Select-String -Path $settings -Pattern 'streamerMode' | ForEach-Object {
			Write-Host ('settings: ' + $_.Line.Trim())
		}
	}
	Write-Host '::endgroup::'
	$results += ('{0} launch {1}: {2}' -f $Label, $launch, $result)
}

$results | ForEach-Object { Write-Host $_ }
$results | Set-Content -Path (Join-Path $Out ($Label + '-summary.txt')) -Encoding ascii
$hash | Set-Content -Path (Join-Path $Out ($Label + '-exe-sha256.txt')) -Encoding ascii
