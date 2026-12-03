# Mirrors the shared protocol headers from esp32\smartclass into this sketch
# folder so the Arduino IDE can build it (the IDE compiles only files inside
# the sketch folder). The copies in this folder are generated — edit the
# originals in esp32\smartclass and rerun this script after any change.
$ErrorActionPreference = 'Stop'
$source = Join-Path $PSScriptRoot '..\smartclass'
$headers = @(
    'enrollment_auth.h',
    'enrollment_capture.h',
    'enrollment_flow.h',
    'enrollment_inventory.h',
    'enrollment_journal.h',
    'enrollment_recovery.h',
    'enrollment_sensor.h',
    'enrollment_step.h',
    'template_install.h',
    'template_upload.h'
)
foreach ($header in $headers) {
    Copy-Item -LiteralPath (Join-Path $source $header) -Destination $PSScriptRoot -Force
    Write-Host "Synced $header"
}
Write-Host 'Shared headers are up to date.'
