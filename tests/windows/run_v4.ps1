# run_v4.ps1 <ironc.exe> <corpus dir>: build + run every fixture with an .expected sibling.
param([string]$Ironc, [string]$Corpus)
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$OutputEncoding = [Text.Encoding]::UTF8
$pass = 0; $fail = 0; $skip = 0
$work = Join-Path $env:TEMP "iron-v4"
New-Item -ItemType Directory -Force -Path $work | Out-Null
# The crypto module needs OpenSSL: from the runtime bundle, or found by
# CMake when ironc was built. Without either, crypto programs stop with
# "built without OpenSSL"; skip those fixtures then, and say so.
$probeSrc = Join-Path $work "crypto_probe.iron"
$probeExe = Join-Path $work "crypto_probe.exe"
Set-Content -Path $probeSrc -Value "import crypto`nfunc main() {`n    println(`"{Crypto.random_bytes(4).byte_len()}`")`n}"
$noCrypto = $true
& $Ironc build -o $probeExe $probeSrc 2>&1 | Out-Null
if ($LASTEXITCODE -eq 0 -and (Test-Path $probeExe)) {
    $probeOut = & $probeExe 2>&1 | Out-String
    if ($LASTEXITCODE -eq 0 -and $probeOut.Trim() -eq "4") { $noCrypto = $false }
}
if ($noCrypto) { Write-Output "note: this ironc has no OpenSSL (no runtime bundle, none found by CMake); skipping fixtures that import crypto" }
# The programs the borrow checker refuses on purpose, by their path below
# tests/: they are built without it, as tests/run_tests.sh builds them
# (tests/support/borrow_mode.sh has the rule).
$tests = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$unchecked = @{}
foreach ($list in "rejections.txt", "traps.txt") {
    foreach ($line in Get-Content (Join-Path $tests "integration/borrow_corpora/$list")) {
        if ($line -match '^tests/(.+?\.iron) \|') { $unchecked[$Matches[1]] = $true }
    }
}
if ($unchecked.Count -eq 0) { Write-Output "[FAIL] no program is listed in tests/integration/borrow_corpora"; exit 1 }
Get-ChildItem -Path $Corpus -Recurse -Filter *.iron | Sort-Object FullName | ForEach-Object {
    $src = $_.FullName
    $exp = [IO.Path]::ChangeExtension($src, ".expected")
    $head = Get-Content $src -TotalCount 10 | Out-String
    # The same rules as tests/run_tests.sh: @posix-only fixtures are skipped,
    # @compile-only ones are built and not run, @expect-panic ones must exit
    # non-zero with the substring on stderr, and @expected-pass-after
    # fixtures run like any other (every parked phase is in the past).
    if ($head -match '@posix-only') { $skip++; return }
    if ($noCrypto -and ((Get-Content $src -Raw) -match '(?m)^import crypto')) { $skip++; return }
    $compileOnly = $head -match '@compile-only'
    $panic = $null
    if ($head -match '@expect-panic:\s*(.+)') { $panic = $Matches[1].Trim() }
    if (-not $compileOnly -and -not $panic -and -not (Test-Path $exp)) { $skip++; return }
    $name = $_.BaseName
    $exe = Join-Path $work ($name + ".exe")
    $below = $src.Substring($tests.Length).TrimStart('\', '/').Replace('\', '/')
    $mode = @()
    if ($unchecked[$below] -or $head -match '(?m)^(--|//) @unchecked\s*$') { $mode = @("--borrow-check=off") }
    $build = & $Ironc build @mode -o $exe $src 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $exe)) {
        $fail++; Write-Output ("[FAIL] " + $name + " (build)"); Write-Output (($build -split "`n" | Where-Object { $_ -match 'error' } | Select-Object -First 3) -join "`n"); return
    }
    if ($compileOnly) { $pass++; return }
    # Start the program with its handle kept and read its two streams as
    # UTF-8 through pipes (the console pipeline would re-decode UTF-8 as
    # ANSI). Start-Process -Wait looks the process up again after creating
    # it: a program that had already exited made it fail with "the process
    # has exited" and leave the output file open, and the fixture was then
    # judged by the output and exit status of the fixture before it (#2025).
    $psi = New-Object Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.WorkingDirectory = (Get-Location).Path
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
    $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
    $p = $null; $stdout = $null; $stderr = $null
    try {
        $p = [Diagnostics.Process]::Start($psi)
        $readOut = $p.StandardOutput.ReadToEndAsync()
        $readErr = $p.StandardError.ReadToEndAsync()
        $p.WaitForExit()
        $stdout = $readOut.Result -replace "`r", ""
        $stderr = $readErr.Result -replace "`r", ""
    } catch {
        $fail++; Write-Output ("[FAIL] " + $name + " (could not be run: " + $_.Exception.Message + ")"); return
    }
    if ($panic) {
        if ($p.ExitCode -ne 0 -and $stderr.Contains($panic)) { $pass++ } else {
            $fail++; Write-Output ("[FAIL] " + $name + " (@expect-panic: exit " + $p.ExitCode + ", stderr missing '" + $panic + "')")
            Write-Output ("  got:  " + (($stderr.TrimEnd() -split "`n" | Select-Object -First 2) -join " | "))
        }
        return
    }
    $out = $stdout + $stderr
    $want = (([IO.File]::ReadAllText($exp, [Text.Encoding]::UTF8)) -replace "`r", "")
    if ($out.TrimEnd() -eq $want.TrimEnd()) { $pass++ } else {
        $fail++; Write-Output ("[FAIL] " + $name + " (output)")
        Write-Output ("  want: " + (($want.TrimEnd() -split "`n" | Select-Object -First 2) -join " | "))
        Write-Output ("  got:  " + (($out.TrimEnd() -split "`n" | Select-Object -First 2) -join " | "))
        # The first two lines can match while a later one differs: name the
        # first differing line so the failure is never invisible.
        $wl = $want.TrimEnd() -split "`n"; $ol = $out.TrimEnd() -split "`n"
        for ($i = 0; $i -lt [Math]::Max($wl.Count, $ol.Count); $i++) {
            $w = if ($i -lt $wl.Count) { $wl[$i] } else { "<missing>" }
            $o = if ($i -lt $ol.Count) { $ol[$i] } else { "<missing>" }
            if ($w -cne $o) {
                Write-Output ("  first difference, line " + ($i + 1) + ": want '" + $w + "' got '" + $o + "'")
                break
            }
        }
    }
}
Write-Output ("PASS=" + $pass + " FAIL=" + $fail + " SKIPPED=" + $skip)
if ($fail -gt 0) { exit 1 }
