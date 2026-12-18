[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('release','alpha','unstable')][string]$Channel,
    [Parameter(Mandatory)][ValidatePattern('^\d+\.\d+\.\d+$')][string]$Version,
    [ValidateRange(1,999999)][int]$AlphaRevision = 1,
    [Parameter(Mandatory)][string]$RuntimeRoot,
    [Parameter(Mandatory)][string]$YouTubeDesktopClientJson,
    [switch]$IsolatedShowcase
)
$ErrorActionPreference = 'Stop'
if ($IsolatedShowcase -and ($Channel -ne 'unstable' -or -not $Version.StartsWith('2.'))) {
    throw 'The isolated 2.0 showcase must use a 2.x unstable version.'
}
. (Join-Path $PSScriptRoot 'YouTubeDesktopRegistration.ps1')
. (Join-Path $PSScriptRoot 'RuntimePayloadPolicy.ps1')
$projectRoot = Split-Path -Parent $PSScriptRoot
$runtime = (Resolve-Path -LiteralPath $RuntimeRoot).Path
$tag = if ($Channel -eq 'alpha') { "v$Version-alpha.$AlphaRevision" } elseif ($Channel -eq 'unstable') { "v$Version-unstable.$AlphaRevision" } else { "v$Version" }
$output = Join-Path $projectRoot "artifacts/channel-$tag"
if (Test-Path -LiteralPath $output) { throw "Output already exists: $output" }
$registration = Get-YouTubeDesktopRegistration -Path $YouTubeDesktopClientJson
Assert-PulseWeaverRuntimeComponents -Root $runtime
foreach ($relative in @('obs-plugins/64bit/altron-teleport.dll','data/obs-plugins/altron-teleport/white-teleport.effect')) {
    if (!(Test-Path -LiteralPath (Join-Path $runtime $relative))) { throw "Build the altron-teleport native target before packaging: $relative" }
}
foreach ($folder in @('bin','data','obs-plugins')) { Assert-PulseWeaverRuntimeTree -Root (Join-Path $runtime $folder) }
$payload = Join-Path $output 'payload'
New-Item -ItemType Directory -Path $payload -Force | Out-Null
foreach ($folder in @('bin','data','obs-plugins')) {
    Copy-Item -LiteralPath (Join-Path $runtime $folder) -Destination $payload -Recurse
}
# Only the staged payload is stripped. The running build and its configuration are untouched.
$payloadPrefix = [IO.Path]::GetFullPath($payload) + [IO.Path]::DirectorySeparatorChar
Get-ChildItem -LiteralPath $payload -Recurse -File -Filter '*.pdb' | ForEach-Object {
    if (-not $_.FullName.StartsWith($payloadPrefix,[StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid staged path' }
    Remove-Item -LiteralPath $_.FullName
}
Assert-PulseWeaverRuntimeTree -Root $payload
$regDir = Join-Path $payload 'data/pulse-weaver'
New-Item -ItemType Directory -Path $regDir -Force | Out-Null
[IO.File]::WriteAllText((Join-Path $regDir 'youtube-desktop-client.json'),$registration)
$identity = @{schema=1;channel=$(if($Channel -eq 'alpha'){'windows-alpha'}elseif($Channel -eq 'unstable'){'windows-unstable'}else{'windows-private'});tag=$tag}
if ($IsolatedShowcase) { $identity.product = 'studio2-preview' }
$identity | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $payload 'bin/64bit/pulseweaver-update.json') -Encoding utf8
New-Item -ItemType File -Path (Join-Path $payload 'portable_mode.txt') | Out-Null
New-Item -ItemType Directory -Path (Join-Path $payload 'docs') | Out-Null
foreach ($doc in @('PRIVACY.md','TERMS.md')) { Copy-Item -LiteralPath (Join-Path $projectRoot $doc) -Destination (Join-Path $payload 'docs') }
foreach ($doc in @('DISCORD-RECEIVE-ONLY.md','ALPHA-UPGRADES.md','BUILD-MY-SHOW-GUIDE.md','SETUP-WIZARD-GUIDE.md','YOUTUBE-APPLICATION-SETUP.md','RELEASE-2.0.0.md','RELEASE-2.0.1.md','RELEASE-2.0.2.md','RELEASE-2.0.3.md','RELEASE-2.0.4.md','RELEASE-2.0.5.md','LUMIA-GAME-CHALLENGES-2026-10-14.md','LUMIA-IMPORT-LINKS.txt')) {
    Copy-Item -LiteralPath (Join-Path $projectRoot "docs/$doc") -Destination (Join-Path $payload 'docs')
}
$manualDirectory = Join-Path $payload 'docs/manual'
New-Item -ItemType Directory -Path $manualDirectory | Out-Null
foreach ($manual in @('Pulse-Weaver-Studio-Nerds-Introduction.html','Pulse-Weaver-Studio-Nerds-Introduction.pdf','Pulse-Weaver-Studio-Nerds-Introduction.docx')) {
    Copy-Item -LiteralPath (Join-Path $projectRoot "docs/manual/$manual") -Destination $manualDirectory
}
if ($IsolatedShowcase) {
    foreach ($doc in @('PULSEWEAVER-2-DESIGN-RESEARCH.md','PULSEWEAVER-2-PREVIEW.md')) {
        Copy-Item -LiteralPath (Join-Path $projectRoot "docs/$doc") -Destination (Join-Path $payload 'docs')
    }
}
# Publish the isolated gRPC chat transport into every channel's clean payload.
& dotnet publish (Join-Path $projectRoot 'integrations/youtube-chat-stream/PulseWeaver.YouTubeChat.csproj') -c Release -r win-x64 --self-contained true -p:PublishSingleFile=true -p:DebugType=None -o (Join-Path $payload 'bin/64bit/youtube-chat')
if ($LASTEXITCODE -ne 0) { throw 'YouTube streaming transport publish failed.' }
Copy-Item -LiteralPath (Join-Path $projectRoot 'integrations/youtube-chat-stream/LICENSE-proto.txt') -Destination (Join-Path $payload 'bin/64bit/youtube-chat/LICENSE-proto.txt')
Copy-Item -LiteralPath (Join-Path $projectRoot 'integrations/youtube-chat-stream/README.md') -Destination (Join-Path $payload 'bin/64bit/youtube-chat/README.md')
Assert-PulseWeaverRuntimeComponents -Root $payload -IncludeChat
Assert-PulseWeaverRuntimeTree -Root $payload
$pluginStage = Join-Path $output 'lumia'
New-Item -ItemType Directory -Path $pluginStage | Out-Null
foreach($entry in @('main.js','manifest.json','package.json','README.md','SETUP.md','ACTIONS.md','TUTORIAL.md','CHANGELOG.md','LICENSE','assets')) {
    Copy-Item -LiteralPath (Join-Path $projectRoot "integrations/lumia-pulseweaver/$entry") -Destination $pluginStage -Recurse
}
$pluginVersion = (Get-Content -LiteralPath (Join-Path $pluginStage 'manifest.json') -Raw | ConvertFrom-Json).version
$pluginIdentity = Get-Content -LiteralPath (Join-Path $pluginStage 'manifest.json') -Raw | ConvertFrom-Json
if ($pluginIdentity.id -ne 'pulseweavermotionpreview') { throw 'Lumia updates must retain the existing Motion Preview plugin ID.' }
if (@($pluginIdentity.config.alerts | Where-Object { $_.key -like 'keypad_*' -and $_.defaults.on }).Count -ne 0) { throw 'Keypad alerts must default to Off.' }
$packageVersion = (Get-Content -LiteralPath (Join-Path $pluginStage 'package.json') -Raw | ConvertFrom-Json).version
if ($pluginVersion -ne $packageVersion) { throw 'Lumia manifest and package versions do not match.' }
$pluginZip = Join-Path $output "PulseWeaver-Lumia-$pluginVersion.zip"
Compress-Archive -Path (Join-Path $pluginStage '*') -DestinationPath $pluginZip
$plugin = [IO.Path]::ChangeExtension($pluginZip,'.lumiaplugin')
Move-Item -LiteralPath $pluginZip -Destination $plugin
New-Item -ItemType Directory -Force -Path (Join-Path $payload 'integrations') | Out-Null
$altronDocs = Join-Path $payload 'integrations/altron-teleport'
New-Item -ItemType Directory -Path $altronDocs -Force | Out-Null
foreach ($name in @('README.md','VALIDATION.txt')) {
    Copy-Item -LiteralPath (Join-Path $projectRoot "integrations/altron-teleport/$name") -Destination $altronDocs
}
$bundledPluginDirectory = Join-Path $payload 'integrations/lumia'
New-Item -ItemType Directory -Path $bundledPluginDirectory -Force | Out-Null
Copy-Item -LiteralPath $plugin -Destination $bundledPluginDirectory
foreach ($guide in @('README.md','SETUP.md','ACTIONS.md','TUTORIAL.md','CHANGELOG.md','LICENSE')) {
    Copy-Item -LiteralPath (Join-Path $pluginStage $guide) -Destination $bundledPluginDirectory
}
if ($IsolatedShowcase) {
    Copy-Item -LiteralPath (Join-Path $projectRoot 'integrations/streamerbot') -Destination (Join-Path $payload 'integrations/streamerbot') -Recurse
}
Assert-PulseWeaverRuntimeTree -Root $payload
$archive = Join-Path $output 'payload.zip'
Compress-Archive -Path (Join-Path $payload '*') -DestinationPath $archive -CompressionLevel Optimal
$suffix = if ($Channel -eq 'alpha') {'ALPHA'} elseif ($Channel -eq 'unstable') {'UNSTABLE'} else {'RELEASE'}
$publish = Join-Path $output 'setup'
& dotnet publish (Join-Path $PSScriptRoot 'PulseWeaver.PrivateSetup/PulseWeaver.PrivateSetup.csproj') -c Release -r win-x64 --self-contained true `
    -p:PublishSingleFile=true "-p:ReleaseVersion=$Version" "-p:InstallerSuffix=$suffix" "-p:AlphaChannel=$($Channel -eq 'alpha')" "-p:UnstableChannel=$($Channel -eq 'unstable')" `
    "-p:AlphaRevision=$AlphaRevision" "-p:ShowcaseChannel=$($IsolatedShowcase.IsPresent)" "-p:PayloadArchive=$archive" -o $publish
if ($LASTEXITCODE -ne 0) { throw 'Installer publish failed.' }
$name = if ($IsolatedShowcase) { "PulseWeaver-2-Preview-Setup-$Version-unstable.$AlphaRevision.exe" } elseif ($Channel -eq 'alpha') { "PulseWeaver-Setup-$Version-alpha.$AlphaRevision.exe" } elseif ($Channel -eq 'unstable') { "PulseWeaver-Setup-$Version-unstable.$AlphaRevision.exe" } else { "PulseWeaver-Setup-$Version.exe" }
$installer = Join-Path $output $name
Copy-Item -LiteralPath (Join-Path $publish "PulseWeaver-Setup-$Version-$suffix.exe") -Destination $installer
@($installer,$plugin) | ForEach-Object { $h=Get-FileHash -LiteralPath $_ -Algorithm SHA256; "$($h.Hash)  $([IO.Path]::GetFileName($_))" } |
    Set-Content -LiteralPath (Join-Path $output 'SHA256SUMS.txt')
Write-Output $installer
