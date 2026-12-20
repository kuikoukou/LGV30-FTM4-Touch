$ErrorActionPreference = "Continue"
$ProgressPreference = "SilentlyContinue"

function Say($m) { Write-Host "### $m" }

$root = $PSScriptRoot
$outDir = Join-Path $root "out"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null
Say "workspace = $root"

# ---------- 1. nuget.exe ----------
$nuget = Join-Path $root "nuget.exe"
if (-not (Test-Path $nuget)) {
    Say "downloading nuget.exe"
    Invoke-WebRequest -Uri "https://dist.nuget.org/win-x86-commandline/latest/nuget.exe" -OutFile $nuget -TimeoutSec 180
}
Say "nuget = $nuget"

# ---------- 2. WDK via NuGet ----------
$wdkDir = Join-Path $root "wdk"
New-Item -ItemType Directory -Force -Path $wdkDir | Out-Null
foreach ($pkg in @("Microsoft.Windows.WDK.x64", "Microsoft.Windows.WDK.ARM64")) {
    Say "installing $pkg"
    & $nuget install $pkg -Version 10.0.28000.3231 -OutputDirectory $wdkDir -NonInteractive -DirectDownload 2>&1 | Select-Object -Last 3
}

# ---------- 3. headers ----------
$ntddk = Get-ChildItem $wdkDir -Recurse -Filter "ntddk.h" -ErrorAction SilentlyContinue |
         Where-Object { $_.DirectoryName -like "*\km" } | Select-Object -First 1
if (-not $ntddk) { Say "ntddk.h NOT FOUND"; exit 1 }
$kmInc = $ntddk.DirectoryName
$verDir = Split-Path $kmInc -Parent
Say "km inc  = $kmInc"
Say "ver dir = $verDir"

$sharedInc = (Get-ChildItem $wdkDir -Recurse -Filter "spb.h" -ErrorAction SilentlyContinue |
              Where-Object { $_.DirectoryName -like "*\shared" } | Select-Object -First 1).DirectoryName
$wdfInc = (Get-ChildItem $wdkDir -Recurse -Filter "wdf.h" -ErrorAction SilentlyContinue |
           Select-Object -First 1).DirectoryName
$reshubInc = (Get-ChildItem $wdkDir -Recurse -Filter "reshub.h" -ErrorAction SilentlyContinue |
              Select-Object -First 1).DirectoryName
$vhfInc = (Get-ChildItem $wdkDir -Recurse -Filter "vhf.h" -ErrorAction SilentlyContinue |
           Select-Object -First 1).DirectoryName
Say "shared  = $sharedInc"
Say "wdf inc = $wdfInc"
Say "reshub  = $reshubInc"
Say "vhf inc = $vhfInc"

# ---------- 4. libs ----------
$kmLib = (Get-ChildItem $wdkDir -Recurse -Filter "ntoskrnl.lib" -ErrorAction SilentlyContinue |
          Where-Object { $_.DirectoryName -like "*\km\arm64" } | Select-Object -First 1).DirectoryName
Say "km lib  = $kmLib"
$wdfEntry = Get-ChildItem $wdkDir -Recurse -Filter "WdfDriverEntry.lib" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "arm64" } | Select-Object -First 1
$wdfLdr = Get-ChildItem $wdkDir -Recurse -Filter "WdfLdr.lib" -ErrorAction SilentlyContinue |
          Where-Object { $_.FullName -match "arm64" } | Select-Object -First 1
Say "WdfDriverEntry = $($wdfEntry.FullName)"
Say "WdfLdr         = $($wdfLdr.FullName)"
if (-not $kmLib -or -not $wdfEntry) {
    Say "MISSING libs; dumping candidates:"
    Get-ChildItem $wdkDir -Recurse -Filter "Wdf*.lib" -ErrorAction SilentlyContinue | Select-Object -First 20 -ExpandProperty FullName
    exit 1
}

# ---------- 5. MSVC arm64 ----------
$cl = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "cl.exe" -ErrorAction SilentlyContinue |
      Where-Object { $_.FullName -match "Hostx64\\arm64\\cl\.exe$" } | Select-Object -First 1
if (-not $cl) { Say "arm64 cl.exe NOT FOUND"; exit 1 }
$clDir = $cl.DirectoryName
$link = Join-Path $clDir "link.exe"
Say "cl = $($cl.FullName)"

# ---------- 6. compile ----------
$objDir = Join-Path $root "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

# MSVC CRT/VCRuntime headers (excpt.h etc.)
$msvcInc = $null
$p = $clDir
for ($k = 0; $k -lt 4 -and $p; $k++) {
    if ((Split-Path $p -Leaf) -eq "bin") { $msvcInc = Join-Path (Split-Path $p -Parent) "include"; break }
    $p = Split-Path $p -Parent
}
Say "msvc inc = $msvcInc"
if (-not $msvcInc -or -not (Test-Path (Join-Path $msvcInc "excpt.h"))) {
    $e = Get-ChildItem "C:\Program Files\Microsoft Visual Studio" -Recurse -Filter "excpt.h" -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -notmatch "Hostx64\\x86" } | Select-Object -First 1
    if ($e) { $msvcInc = $e.DirectoryName }
    Say "msvc inc fallback = $msvcInc"
}

$incArgs = @("/I$kmInc", "/I$sharedInc", "/I$verDir\ucrt")
$ucrtInc = (Get-ChildItem $wdkDir -Recurse -Filter "ctype.h" -ErrorAction SilentlyContinue |
            Where-Object { $_.DirectoryName -like "*\ucrt" } | Select-Object -First 1).DirectoryName
Say "ucrt inc = $ucrtInc"
if ($ucrtInc -and $ucrtInc -ne (Join-Path $verDir "ucrt")) { $incArgs += "/I$ucrtInc" }
if ($msvcInc) { $incArgs += "/I$msvcInc" }
if ($wdfInc -and $wdfInc -ne $kmInc) { $incArgs += "/I$wdfInc" }
if ($reshubInc) { $incArgs += "/I$reshubInc" }
if ($vhfInc -and $vhfInc -ne $kmInc -and $vhfInc -ne $wdfInc) { $incArgs += "/I$vhfInc" }
Say "includes: $($incArgs -join ' ')"

$defs = @("/D_ARM64_", "/DARM64", "/D_WIN64", "/DNT", "/D_WDM", "/DKMDF", "/DPOOL_NX_OPTIN=1", "/D_UNICODE", "/DUNICODE")
$src = Join-Path $root "src\lgv30tch.c"
$compile = @("/c", "/nologo", "/GS-", "/Zl", "/O2", "/W3", "/WX-") + $defs + $incArgs + @("/Fo:$objDir\", $src)
Say "cl $($compile -join ' ')"
& $cl.FullName @compile 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "COMPILE FAILED ($LASTEXITCODE)"; exit 1 }

# ---------- 7. link ----------
$sysPath = Join-Path $outDir "lgv30tch.sys"

# every arm64 lib dir in the WDK on the LIBPATH, so resolves are by name alone
$allArmLibDirs = Get-ChildItem $wdkDir -Recurse -Filter "*.lib" -ErrorAction SilentlyContinue |
                 Where-Object { $_.FullName -match "arm64" } |
                 Select-Object -ExpandProperty DirectoryName -Unique
$libPaths = @("/LIBPATH:$kmLib")
foreach ($d in $allArmLibDirs) { if ($d -ne $kmLib) { $libPaths += "/LIBPATH:$d" } }
Say "lib dirs = $($allArmLibDirs -join ' | ')"

$libs = @()
foreach ($n in @("ntoskrnl.lib", "hal.lib", "BufferOverflowK.lib", "wdmsec.lib",
                 "libcntpr.lib", "ntstrsafe.lib", "intrincs.lib", "vcruntime.lib")) {
    $f = Get-ChildItem $wdkDir -Recurse -Filter $n -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -match "arm64" } | Select-Object -First 1
    if ($f) { $libs += $f.Name; Say "lib $n = $($f.FullName)" } else { Say "lib $n MISSING" }
}
foreach ($l in @($wdfEntry, $wdfLdr)) {
    if ($l) {
        $libPaths += "/LIBPATH:$($l.DirectoryName)"
        $libs += $l.Name
    }
}
foreach ($n in @("VhfKm.lib", "vhfkm.lib")) {
    $v = Get-ChildItem $wdkDir -Recurse -Filter $n -ErrorAction SilentlyContinue |
         Where-Object { $_.FullName -match "arm64" } | Select-Object -First 1
    if ($v) {
        $libPaths += "/LIBPATH:$($v.DirectoryName)"
        $libs += $v.Name
        Say "vhf lib = $($v.FullName)"
        break
    }
}
Say "libs = $($libs -join ', ')"

$linkArgs = @("/NOLOGO", "/DRIVER", "/SUBSYSTEM:NATIVE", "/MACHINE:ARM64", "/ENTRY:FxDriverEntry",
              "/NODEFAULTLIB", "/OPT:REF", "/OPT:ICF", "/INCREMENTAL:NO", "/OUT:$sysPath") +
            $libPaths + @("$objDir\lgv30tch.obj") + $libs
Say "link $($linkArgs -join ' ')"
& $link @linkArgs 2>&1 | ForEach-Object { Write-Host $_ }
if ($LASTEXITCODE -ne 0) { Say "LINK FAILED ($LASTEXITCODE)"; exit 1 }
Say "built: $sysPath ($((Get-Item $sysPath).Length) bytes)"

# ---------- 8. sign sys + cat ----------
$signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match "\\x64\\" } | Select-Object -First 1
Say "signtool = $($signtool.FullName)"

$pfx = Join-Path $root "tch.pfx"
$cer = Join-Path $root "tch.cer"
$pwdPlain = "lgv30tch"
$pwd = ConvertTo-SecureString -String $pwdPlain -Force -AsPlainText
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=LGV30 Touch Driver" `
        -CertStoreLocation "Cert:\CurrentUser\My" -HashAlgorithm SHA256 `
        -KeyExportPolicy Exportable -NotAfter (Get-Date).AddYears(5)
Export-PfxCertificate -Cert $cert -FilePath $pfx -Password $pwd | Out-Null
Export-Certificate -Cert $cert -FilePath $cer | Out-Null
Say "cert thumbprint = $($cert.Thumbprint)"
& $signtool.FullName sign /fd SHA256 /f $pfx /p $pwdPlain /v $sysPath 2>&1 | ForEach-Object { Write-Host $_ }

# package dir
$pkg = Join-Path $outDir "pkg"
New-Item -ItemType Directory -Force -Path $pkg | Out-Null
Copy-Item $sysPath $pkg -Force
Copy-Item (Join-Path $root "lgv30tch.inf") $pkg -Force

$inf2cat = Get-ChildItem $wdkDir -Recurse -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue |
           Where-Object { $_.FullName -match "\\x86\\" } | Select-Object -First 1
if (-not $inf2cat) {
    $inf2cat = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "Inf2Cat.exe" -ErrorAction SilentlyContinue | Select-Object -First 1
}
if ($inf2cat) {
    Say "inf2cat = $($inf2cat.FullName)"
    & $inf2cat.FullName "/driver:$pkg" /os:10_VB_ARM64 /uselocaltime 2>&1 | ForEach-Object { Write-Host $_ }
    $cat = Join-Path $pkg "lgv30tch.cat"
    if (Test-Path $cat) {
        & $signtool.FullName sign /fd SHA256 /f $pfx /p $pwdPlain /v $cat 2>&1 | ForEach-Object { Write-Host $_ }
    } else {
        Say "cat not generated"
    }
} else {
    Say "Inf2Cat not available"
}

Copy-Item $cer (Join-Path $outDir "tch.cer") -Force
Get-ChildItem $outDir -Recurse -File | ForEach-Object { Say ("artifact: " + $_.FullName + "  " + $_.Length + " bytes") }
