# Windows version of start.sh: audio.cpp, llama-server, the relay, and the bridge that takes the stick's audio
# over USB or Bluetooth. Ctrl+C stops everything this script started.
# Usage: powershell -ExecutionPolicy Bypass -File server\start.ps1 [-Backend cpu|vulkan|cuda]
param([string]$Backend = "cpu")
Set-Location $PSScriptRoot
$models = Join-Path $HOME "models"
$started = @()

function Test-Url($url) {
  try { Invoke-WebRequest $url -TimeoutSec 2 -UseBasicParsing | Out-Null; return $true } catch { return $false }
}

# Runs the server in the background, unless the port already has a healthy one. Returns whether it is up.
function Start-Server($name, $port, $exe, $arguments) {
  if (Test-Url "http://127.0.0.1:$port/health") { Write-Host "$name is already running on :$port"; return $true }
  $log = Join-Path $env:TEMP "$name.log"
  Write-Host "Starting $name on :$port (log: $log)"
  $p = Start-Process $exe ($arguments + @("--host", "127.0.0.1", "--port", $port)) -PassThru -NoNewWindow `
    -RedirectStandardOutput $log -RedirectStandardError "$log.err"
  $script:started += $p
  while (-not (Test-Url "http://127.0.0.1:$port/health")) {
    if ($p.HasExited) { Write-Host "$name failed to start:"; Get-Content "$log.err" -Tail 15; return $false }
    Start-Sleep -Milliseconds 500
  }
  return $true
}

# Installs the winget package when the command is missing, then reloads PATH so this session sees it.
function Install-Package($command, $id) {
  if (Get-Command $command -ErrorAction SilentlyContinue) { return }
  Write-Host "Installing $id"
  winget install --id $id -e --accept-source-agreements --accept-package-agreements
  $env:Path = [Environment]::GetEnvironmentVariable("Path", "Machine") + ";" + [Environment]::GetEnvironmentVariable("Path", "User")
  if (-not (Get-Command $command -ErrorAction SilentlyContinue)) { throw "Couldn't install $id; install it and run this again." }
}

# audio.cpp isn't on winget: unzips the latest release for $Backend into %LOCALAPPDATA%\audio.cpp\<backend>.
function Install-AudioCpp {
  $onPath = Get-Command audiocpp_server -ErrorAction SilentlyContinue
  if ($onPath) { return $onPath.Source }
  $dir = Join-Path $env:LOCALAPPDATA "audio.cpp\$Backend"
  $exe = Join-Path $dir "audiocpp_server.exe"
  if (Test-Path $exe) { return $exe }
  $release = Invoke-RestMethod https://api.github.com/repos/0xShug0/audio.cpp/releases/latest
  # The CUDA build needs its runtime DLLs, which ship in a separate cudart zip, next to the binaries.
  $flavor, $kinds = if ($Backend -eq "cuda") { "cuda12.4", @("bin", "cudart") } else { $Backend, @("bin") }
  foreach ($kind in $kinds) {
    $asset = $release.assets | Where-Object name -like "*-$kind-windows-x64-$flavor.zip" | Select-Object -First 1
    if (-not $asset) { throw "audio.cpp $($release.tag_name) has no $kind-windows-x64-$flavor.zip" }
    $zip = Join-Path $env:TEMP $asset.name
    Write-Host "Downloading $($asset.name)"
    curl.exe -fL --progress-bar -o $zip $asset.browser_download_url
    if ($LASTEXITCODE) { throw "Couldn't download $($asset.name)" }
    Expand-Archive $zip $dir -Force
    Remove-Item $zip
  }
  return $exe
}

# Downloads the model on the first run. The .part file lets an interrupted download resume.
function Get-Model($path, $url) {
  if (Test-Path $path) { return $true }
  Write-Host "Downloading $(Split-Path $path -Leaf)"
  New-Item -ItemType Directory -Force (Split-Path $path) | Out-Null
  curl.exe -fL -C - --progress-bar -o "$path.part" $url
  if ($LASTEXITCODE) { return $false }
  Move-Item "$path.part" $path
  return $true
}

$parakeet = "$models\Parakeet-TDT-0.6B-v3-GGUF\parakeet-tdt-0.6b-v3-q8_0.gguf"
$gemma = "$models\gemma-3-4b-it-GGUF\gemma-3-4b-it-Q4_K_M.gguf"

try {
  Install-Package llama-server ggml.llamacpp
  Install-Package ffmpeg Gyan.FFmpeg
  Install-Package uv astral-sh.uv
  $audiocpp = Install-AudioCpp
  if (-not (Get-Model $parakeet "https://huggingface.co/audio-cpp/audio.cpp-gguf/resolve/main/Parakeet-TDT-0.6B-v3-GGUF/parakeet-tdt-0.6b-v3-q8_0.gguf")) { exit 1 }
  Get-Model $gemma "https://huggingface.co/ggml-org/gemma-3-4b-it-GGUF/resolve/main/gemma-3-4b-it-Q4_K_M.gguf" | Out-Null

  # Only llama-server answers /props: another app's llama-server on 8080 would get the audio (see start.sh).
  if (Test-Url "http://127.0.0.1:8080/props") {
    Write-Host "Port 8080 is a llama-server, not Parakeet. Another app is using it; quit that app and run this again."
    exit 1
  }
  if (-not (Start-Server audiocpp 8080 $audiocpp @("--backend", $Backend, "--task", "asr", "--family", "parakeet_tdt",
        "--model-id", "parakeet", "--model", $parakeet))) { exit 1 }
  if (-not (Start-Server llama 8081 llama-server @("-np", "1", "-c", "8192", "-m", $gemma))) {
    Write-Host "Continuing without cleanup: you get the raw transcript"
  }
  $script:started += Start-Process uv @("run", "bridge.py") -PassThru -NoNewWindow
  # uv downloads a Python on first use, so Python itself needn't be installed.
  uv run relay.py
} finally {
  $started | Where-Object { -not $_.HasExited } | Stop-Process -Force
}
