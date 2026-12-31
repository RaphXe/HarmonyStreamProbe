param(
  [string]$DevEcoRoot = 'E:/project/tools/DevEcoStudio-26.0.0.865'
)
$ErrorActionPreference = 'Stop'
$project = $PSScriptRoot
# Refuse legacy staging layouts that would silently bundle a player APK.
$raw = Join-Path $project 'entry/src/main/resources/rawfile'
$unexpected = Get-ChildItem -LiteralPath $raw -Recurse -File -Filter '*.apk' | Where-Object {
  $_.FullName -notin @((Join-Path $raw 'a2oh/framework-probe.apk'), (Join-Path $raw 'a2oh/framework-res.apk'))
}
if ($unexpected) { throw 'Keep game APKs outside rawfile. Players import their own copy in the launcher.' }
$env:DEVECO_SDK_HOME = Join-Path $DevEcoRoot 'sdk'
$env:JAVA_HOME = Join-Path $DevEcoRoot 'jbr'
$env:HVIGOR_USER_HOME = Join-Path $project '.hvigor-user'
$node = Join-Path $DevEcoRoot 'tools/node/node.exe'
$buildTool = Join-Path $DevEcoRoot 'tools/hvigor/hvigor/bin/hvigor.js'
$packages = Join-Path $project 'node_modules'
$vendor = Join-Path $packages '@ohos'
$ohpm = Join-Path $DevEcoRoot 'tools/ohpm/bin/ohpm.bat'
foreach ($required in $env:DEVECO_SDK_HOME,$node,$buildTool,$ohpm) {
  if (-not (Test-Path -LiteralPath $required)) { throw "DevEco component missing: $required" }
}
New-Item -ItemType Directory -Path $vendor -Force | Out-Null
foreach ($name in 'hvigor','hvigor-ohos-plugin') {
  $bundled = Join-Path $DevEcoRoot "tools/hvigor/$name"
  $alias = Join-Path $vendor $name
  if (Test-Path -LiteralPath (Join-Path $bundled 'package.json')) {
    if (-not (Test-Path -LiteralPath $alias)) {
      New-Item -ItemType Junction -Path $alias -Target $bundled | Out-Null
    }
  }
}
$env:NODE_PATH = $packages + ';' + $env:NODE_PATH
$env:PATH = ((Join-Path $env:JAVA_HOME 'bin'),(Split-Path $node),(Split-Path $ohpm),$env:PATH) -join ';'
Push-Location -LiteralPath $project
try {
  & $node $buildTool assembleHap --mode module -p product=default -p module=entry@default -p buildMode=debug --no-daemon
  if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
} finally {
  Pop-Location
}
