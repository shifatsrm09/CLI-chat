$ErrorActionPreference = 'Stop'
Push-Location -LiteralPath $PSScriptRoot
try {
    cmake -S . -B .glu-build -G Ninja -DCMAKE_BUILD_TYPE=Release
    if ($LASTEXITCODE) { exit $LASTEXITCODE }

    cmake --build .glu-build --target glu
    if ($LASTEXITCODE) { exit $LASTEXITCODE }

    cmake --install .glu-build --prefix build --component Desktop
    if ($LASTEXITCODE) { exit $LASTEXITCODE }
    Write-Host "Build successful" -ForegroundColor Green
}
finally {
    Pop-Location
}
