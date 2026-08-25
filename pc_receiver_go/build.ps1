[CmdletBinding()]
param(
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'dist')
)

$ErrorActionPreference = 'Stop'

$goCommand = Get-Command 'go.exe' -ErrorAction SilentlyContinue
if ($null -eq $goCommand) {
    $installedGo = 'C:\Program Files\Go\bin\go.exe'
    if (-not (Test-Path -LiteralPath $installedGo)) {
        throw 'go.exe를 찾지 못했습니다. Go를 설치하거나 PATH를 갱신하세요.'
    }
    $goExecutable = $installedGo
} else {
    $goExecutable = $goCommand.Source
}

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$cacheRoot = Join-Path $PSScriptRoot '.cache'
$env:GOCACHE = Join-Path $cacheRoot 'go-build'
$env:GOPATH = Join-Path $cacheRoot 'gopath'

$guiOutput = Join-Path $OutputDirectory 'CanonTetherReceiverGo.exe'
$cliOutput = Join-Path $OutputDirectory 'CanonTetherReceiverGoCLI.exe'
$resourceOutput = Join-Path $PSScriptRoot 'rsrc_windows_amd64.syso'
$manifestPath = Join-Path $PSScriptRoot 'app.manifest'
$iconPath = Join-Path $PSScriptRoot 'CanonTetherReceiverGo.ico'

Push-Location $PSScriptRoot
try {
    $resourceNeedsUpdate = -not (Test-Path -LiteralPath $resourceOutput)
    if (-not $resourceNeedsUpdate) {
        $resourceTime = (Get-Item -LiteralPath $resourceOutput).LastWriteTimeUtc
        $resourceNeedsUpdate = (Get-Item -LiteralPath $manifestPath).LastWriteTimeUtc -gt $resourceTime -or `
            (Get-Item -LiteralPath $iconPath).LastWriteTimeUtc -gt $resourceTime
    }
    if ($resourceNeedsUpdate) {
        & $goExecutable run github.com/akavel/rsrc@v0.10.2 `
            -arch amd64 `
            -manifest $manifestPath `
            -ico $iconPath `
            -o $resourceOutput
        if ($LASTEXITCODE -ne 0) {
            throw 'Windows 아이콘/매니페스트 리소스 생성이 실패했습니다.'
        }
    }

    & $goExecutable test -count=1 ./...
    if ($LASTEXITCODE -ne 0) {
        throw 'Go 테스트가 실패했습니다.'
    }

    & $goExecutable build -buildvcs=false -trimpath -ldflags '-s -w -H=windowsgui' -o $guiOutput .
    if ($LASTEXITCODE -ne 0) {
        throw 'GUI 실행 파일 빌드가 실패했습니다.'
    }

    & $goExecutable build -buildvcs=false -trimpath -ldflags '-s -w' -o $cliOutput .
    if ($LASTEXITCODE -ne 0) {
        throw 'CLI 실행 파일 빌드가 실패했습니다.'
    }
} finally {
    Pop-Location
}

Get-FileHash -Algorithm SHA256 -LiteralPath $guiOutput, $cliOutput |
    Select-Object Path, Hash
