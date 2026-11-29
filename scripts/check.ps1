param(
    [string[]]$Presets = @("asan-ubsan", "tsan", "release")
)

$ErrorActionPreference = "Stop"

$wslPath = (wsl -d Ubuntu -- wslpath -a ($PWD.Path -replace '\\', '/')).Trim()
$presetArgs = $Presets -join " "

Write-Host "Running check.sh in WSL Ubuntu at $wslPath for presets: $presetArgs"
wsl -d Ubuntu -- bash -lc "cd '$wslPath' && chmod +x scripts/check.sh && ./scripts/check.sh $presetArgs"
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}
