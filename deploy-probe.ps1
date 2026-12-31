param(
  [string]$DevEcoRoot = 'E:/project/tools/DevEcoStudio-26.0.0.865'
)
$ErrorActionPreference = 'Stop'
$project = $PSScriptRoot
$bundle = 'com.example.harmonystreamprobe'
$SdkTools = Join-Path $DevEcoRoot 'sdk/default/openharmony/toolchains'
$hdc = Join-Path $SdkTools 'hdc.exe'
$check = Join-Path $SdkTools 'lib/hap-sign-tool.jar'
$java = Join-Path $DevEcoRoot 'jbr/bin/java.exe'
$artifactDir = Join-Path $project 'entry/build/default/outputs/default'
$hap = Join-Path $artifactDir 'entry-default-signed.hap'
if (-not (Test-Path -LiteralPath $hap -PathType Leaf)) { throw 'Build a signed HAP before installing the probe.' }
$targetLines = @(& $hdc list targets -v | Where-Object { $_ -match '^\S+\s+USB\s+Connected\b' })
if ($targetLines.Count -ne 1) { throw 'Connect exactly one authorized HDC USB device.' }
$target = ($targetLines[0] -split '\s+')[0]
$root = Join-Path $project '.local-verification'
New-Item -ItemType Directory -Path $root -Force | Out-Null
$outCert = Join-Path $root 'probe-signature.cer'
$outProfile = Join-Path $root 'probe-profile.p7b'
& $java -jar $check verify-app -inFile $hap -outCertChain $outCert -outProfile $outProfile | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'HAP signature verification failed.' }
$processes = @(& $hdc -t $target shell "ps -A -o NAME | grep $bundle")
if ($processes.Count -gt 1 -or ($processes.Count -eq 1 -and $processes[0].Trim() -ne $bundle)) {
  throw 'A guest process is active. Exit the game before installing.'
}
$install = @(& $hdc -t $target install -r $hap)
$install
if ($LASTEXITCODE -ne 0 -or ($install -join ' ') -notmatch '(?i)successfully|success$') { throw 'The device did not confirm HAP installation.' }
& $hdc -t $target shell aa start -b $bundle -a EntryAbility
