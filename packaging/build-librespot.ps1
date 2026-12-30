# Compila o librespot 0.8.0 oficial com as correções de packaging\librespot\*.patch, em out\librespot\librespot.exe.
# O CMake copia esse executável para o lado do Tonal.exe, e o release.ps1 o põe no pacote.
#
# webapi-uris.patch: desde nov/2026 o Spotify manda as listas soltas de faixas (busca, populares) com o contexto
# "spotify:webapi:<id>", que o 0.8.0 tenta resolver e recusa (403 "Restriction violated"). Quando sair um librespot
# com a correção (https://github.com/librespot-org/librespot/pull/1870), dá para voltar ao oficial.
#
# Uso: .\packaging\build-librespot.ps1      (precisa de Git, Rust e Visual Studio com C++)
$ErrorActionPreference = "Stop"

$tag = "v0.8.0"
$commit = "d36f9f1907e8cc9d68a93f8ebc6b627b1bf7267d"
$out = Join-Path (Split-Path $PSScriptRoot -Parent) "out\librespot"
$src = Join-Path $out "src"
$target = Join-Path $out "target"

function Check($what) { if ($LASTEXITCODE -ne 0) { throw "$what falhou (código $LASTEXITCODE)" } }
if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) { $env:Path += ";$env:USERPROFILE\.cargo\bin" }
if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) { throw "Rust não encontrado (https://rustup.rs)." }

# O git e o cargo escrevem o andamento no stderr: só o código de saída diz se falhou.
$ErrorActionPreference = "Continue"
New-Item -ItemType Directory -Force $out | Out-Null
if (Test-Path $src) { Remove-Item $src -Recurse -Force }
# autocrlf desligado: com CRLF os patches não se aplicam.
git clone -q -c core.autocrlf=false -c advice.detachedHead=false --depth 1 -b $tag https://github.com/librespot-org/librespot $src
Check "git clone"
if ((git -C $src rev-parse HEAD) -ne $commit) { throw "A tag $tag do librespot não aponta mais para $commit." }
foreach ($patch in Get-ChildItem (Join-Path $PSScriptRoot "librespot") -Filter *.patch) {
    git -C $src apply $patch.FullName
    Check "git apply $($patch.Name)"
}

Push-Location $src
try {
    cargo build --release --locked --target-dir $target
    Check "cargo build"
} finally { Pop-Location }
Copy-Item (Join-Path $target "release\librespot.exe") $out -Force -ErrorAction Stop
& (Join-Path $out "librespot.exe") --version
