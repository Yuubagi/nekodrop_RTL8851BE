# SPDX-License-Identifier: GPL-2.0-only
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$adapter = Get-NetAdapter -Physical | Where-Object {
  $_.PnPDeviceID -like 'PCI\VEN_10EC&DEV_B851&SUBSYS_E100105B&REV_00\*' -and $_.Status -eq 'Up'
} | Select-Object -First 1
if (-not $adapter) { throw 'Connect the RTL8851BE to Wi-Fi using its Realtek driver first.' }
$source = Join-Path $PSScriptRoot 'ProbeWlanProfiles.cs'
if ($PSVersionTable.PSEdition -eq 'Desktop') {
  Add-Type -Path $source -ReferencedAssemblies 'System.dll', 'System.Xml.dll'
} else {
  Add-Type -Path $source
}
$wlan = [NekoDrop.Probe.WlanProfiles]::new()
try {
  $wlan.Capture([guid]$adapter.InterfaceGuid)
  if ($wlan.PromptToSavePeapCredential()) { 'Saved the Wi-Fi recovery credential for this Windows user.' }
  else { 'No credential was saved.' }
} finally { $wlan.Dispose() }
