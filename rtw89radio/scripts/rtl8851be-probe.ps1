# SPDX-License-Identifier: GPL-2.0-only
[CmdletBinding(DefaultParameterSetName = 'Package')]
param(
  [Parameter(Mandatory, ParameterSetName = 'Package')][switch]$Package,
  [Parameter(Mandatory, ParameterSetName = 'Probe')][switch]$Probe,
  [Parameter(Mandatory, ParameterSetName = 'Probe')][string]$ProbeExe,
  [Parameter(Mandatory, ParameterSetName = 'Probe')][string]$VendorInf,
  [Parameter(ParameterSetName = 'Probe')][ValidateSet('id', 'power', 'rom', 'firmware', 'jp-tx', 'jp-radio-link', 'jp-indoor-radio-link', 'concurrent')][string]$Stage = 'id',
  [Parameter(ParameterSetName = 'Probe')][string]$StationRadioExe,
  [Parameter(ParameterSetName = 'Probe')][ValidateSet(6,9,44)][int]$StationChannel = 6,
  [Parameter(ParameterSetName = 'Probe')][switch]$IndoorAwdl44,
  [Parameter(ParameterSetName = 'Probe')][ValidateRange(60,240)][int]$ConcurrentSeconds = 100,
  [Parameter(ParameterSetName = 'Probe')][ValidatePattern('^(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$')][string]$StationBssid,
  [Parameter(ParameterSetName = 'Probe')][scriptblock]$OnConcurrentReady,
  [Parameter(ParameterSetName = 'Probe')][switch]$AllowEnterpriseReauthentication
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. "$repo\scripts\toolchain.ps1"
$tools = Initialize-Toolchain
$native = Join-Path $env:SystemRoot 'System32'
$pnp = Join-Path $native 'pnputil.exe'
$out = Join-Path $repo 'build\rtl8851be-probe'
$hardware = 'PCI\VEN_10EC&DEV_B851&SUBSYS_E100105B&REV_00'
$infName = 'nekodrop_rtl8851be_probe.inf'
$inf = Join-Path $out $infName
$certificate = Join-Path $out 'rtl8851be-probe.cer'

if ($Package) {
  & "$repo\driver\regproxy\build.ps1"
  New-Item -ItemType Directory -Force $out | Out-Null
  # Curate a package that can only bind this board. Keep the production INF intact.
  $template = Get-Content -LiteralPath "$repo\driver\regproxy\winawdl_regproxy.inf" -Raw
  $models = '(?ms)(^\[Models\.NTamd64\.10\.0\.\.\.19041\]\r?\n).*?(?=^\[)'
  if ([regex]::Matches($template, $models).Count -ne 1) { throw 'Unexpected proxy INF model table' }
  $template = [regex]::Replace($template, $models, { param($match)
    $match.Groups[1].Value + "%DeviceDescRtl8922% = RegProxy, $hardware`r`n`r`n"
  })
  $template = $template.Replace('winawdl_regproxy.cat', 'nekodrop_rtl8851be_probe.cat')
  $template = $template.Replace('Realtek RTL8922AE', 'Realtek RTL8851BE')
  Set-Content -LiteralPath $inf -Value $template -Encoding Ascii
  Copy-Item -LiteralPath "$repo\driver\regproxy\build\winawdl_regproxy.dll" -Destination $out -Force
  & $tools.StampInf -f $inf -d '*' -v '0.1.0.0'
  if ($LASTEXITCODE) { throw "StampInf failed ($LASTEXITCODE)" }
  & $tools.Inf2Cat "/driver:$out" /os:10_X64 /uselocaltime
  if ($LASTEXITCODE) { throw "Inf2Cat failed ($LASTEXITCODE)" }
  $cert = New-SelfSignedCertificate -Type CodeSigningCert `
      -Subject 'CN=NekoDrop RTL8851BE board probe' -CertStoreLocation Cert:\CurrentUser\My `
      -KeyExportPolicy NonExportable -HashAlgorithm SHA256 -NotAfter (Get-Date).AddDays(7)
  try {
    & $tools.SignTool sign /fd SHA256 /sha1 $cert.Thumbprint /s My `
        (Join-Path $out 'nekodrop_rtl8851be_probe.cat') (Join-Path $out 'winawdl_regproxy.dll')
    if ($LASTEXITCODE) { throw "SignTool failed ($LASTEXITCODE)" }
    Export-Certificate -Cert $cert -FilePath $certificate | Out-Null
  } finally {
    Remove-Item -LiteralPath "Cert:\CurrentUser\My\$($cert.Thumbprint)" -DeleteKey
  }
  "Probe package: $out"
  return
}

$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
  throw 'The probe needs Windows administrator privileges to switch and restore the driver.'
}
$ProbeExe = (Resolve-Path -LiteralPath $ProbeExe).Path
$VendorInf = (Resolve-Path -LiteralPath $VendorInf).Path
$probeArguments = "rtl8851be-$Stage"
if ($Stage -eq 'concurrent') {
  $StationRadioExe = (Resolve-Path -LiteralPath $StationRadioExe).Path
  if (-not $StationBssid -or -not $OnConcurrentReady) { throw 'A specific tethering BSSID and a local AWDL test client are required.' }
}
if (-not (Test-Path -LiteralPath $tools.DevCon)) { throw 'WDK devcon.exe was not found' }
$cards = @(Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId.StartsWith("$hardware\", [StringComparison]::OrdinalIgnoreCase) })
if ($cards.Count -ne 1) { throw 'Exactly one E100105B revision 00 adapter is required' }
$instance = $cards[0].InstanceId
function Get-DriverValue($key) {
  (Get-PnpDeviceProperty -InstanceId $instance -KeyName "DEVPKEY_Device_$key").Data
}
$original = Get-DriverValue DriverInfPath
$originalService = Get-DriverValue Service
if ($original -notmatch '^oem\d+\.inf$' -or (Get-DriverValue DriverProvider) -notmatch 'Realtek') {
  throw 'The Realtek vendor driver must be active before testing'
}
if ((Get-FileHash -LiteralPath $VendorInf).Hash -ne (Get-FileHash -LiteralPath (Join-Path "$env:SystemRoot\INF" $original)).Hash) {
  throw 'The exported driver INF does not match the currently installed INF'
}
$cert = [Security.Cryptography.X509Certificates.X509Certificate2]::new($certificate)
$published = {
  ([xml](& $pnp /enum-drivers /format xml | Out-String)).PnpUtil.Driver |
    Where-Object OriginalName -EQ $infName | ForEach-Object DriverName
}
if (& $published) { throw 'Remove the existing test package before starting another run' }
$wlan = $null
$adapter = Get-NetAdapter -Physical | Where-Object {
  $_.PnPDeviceID -eq $instance -and $_.Status -notin 'Not Present', 'Disabled'
} | Select-Object -First 1
if ($adapter) {
  $wlanSource = Join-Path $PSScriptRoot 'ProbeWlanProfiles.cs'
  if ($PSVersionTable.PSEdition -eq 'Desktop') {
    Add-Type -Path $wlanSource -ReferencedAssemblies 'System.dll', 'System.Xml.dll'
  } else {
    Add-Type -Path $wlanSource
  }
  $wlan = [NekoDrop.Probe.WlanProfiles]::new()
  $wlan.Capture([guid]$adapter.InterfaceGuid)
  if ($wlan.ConnectedEnterpriseProfile -and -not ($AllowEnterpriseReauthentication -or $wlan.HasSavedPeapCredential)) {
    $wlan.Dispose()
    throw 'This adapter has an 802.1X Wi-Fi profile. A driver rebind can lose the saved EAP sign-in. The Wi-Fi driver was not changed.'
  }
  if ($wlan.HasSavedPeapCredential) { 'A Wi-Fi recovery credential is available for the connected PEAP profile.' }
  elseif ($wlan.ConnectedEnterpriseProfile) { '802.1X authentication may require signing in again after the probe.' }
  if ($adapter.Status -eq 'Up' -and (-not $wlan.HadConnection -or $wlan.SavedCount -eq 0)) {
    $wlan.Dispose()
    throw 'Could not preserve the connected WLAN profile. The Wi-Fi driver was not changed.'
  }
  "Preserved $($wlan.SavedCount) WLAN profile(s) in memory."
}
$guard = Join-Path $out ([guid]::NewGuid().ToString() + '.restored')
$stores = @('Root', 'TrustedPublisher')
$newStores = @($stores | Where-Object { -not (Test-Path -LiteralPath "Cert:\LocalMachine\$_\$($cert.Thumbprint)") })

# An independent elevated process runs recovery even if the test host goes
# away while Wi-Fi is disconnected. Recovery is scoped to this test package.
$state = @{
  Pnp = $pnp; DevCon = $tools.DevCon; Original = $original; VendorInf = $VendorInf;
  Hardware = $hardware; InfName = $infName; Guard = $guard; Thumbprint = $cert.Thumbprint;
  Stores = $newStores; Log = (Join-Path $out 'watchdog.log')
  DeadlineSeconds = $(if ($Stage -like 'jp-*-link' -or $Stage -eq 'concurrent') { 245 } else { 65 })
} | ConvertTo-Json -Compress
$data = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes($state))
$watchdog = @'
$s = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('__STATE__')) | ConvertFrom-Json
Start-Sleep -Seconds $s.DeadlineSeconds
if (Test-Path -LiteralPath $s.Guard) { Remove-Item -LiteralPath $s.Guard; exit }
Start-Transcript -Path $s.Log -Force | Out-Null
try {
  & $s.DevCon update $s.VendorInf $s.Hardware
  $store = [xml](& $s.Pnp /enum-drivers /format xml | Out-String)
  $store.PnpUtil.Driver | Where-Object OriginalName -EQ $s.InfName | ForEach-Object {
    if ($_.DriverName -match '^oem\d+\.inf$') { & $s.Pnp /delete-driver $_.DriverName /uninstall }
  }
  & $s.Pnp /scan-devices
  foreach ($name in $s.Stores) { Remove-Item -LiteralPath "Cert:\LocalMachine\$name\$($s.Thumbprint)" -ErrorAction SilentlyContinue }
} finally { Stop-Transcript | Out-Null }
'@
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($watchdog.Replace('__STATE__', $data)))
$windowsPowerShell = Join-Path $native 'WindowsPowerShell\v1.0\powershell.exe'

$changed = $false
$dmaWorkspace = $null
try {
  if ($Stage -in 'firmware', 'jp-tx', 'jp-radio-link', 'jp-indoor-radio-link', 'concurrent') {
    . (Join-Path $PSScriptRoot 'ProbeSystemDma.ps1')
    $firmwarePath = (Resolve-Path -LiteralPath "$repo\third_party\linux-firmware-rtl8851be").Path
    $dmaWorkspace = New-Rtl8851beDmaWorkspace $ProbeExe $firmwarePath
    Invoke-Rtl8851beDmaProbe $dmaWorkspace 'dma-check'
    if ($Stage -eq 'concurrent') {
      if (-not $adapter -or -not $wlan.HadConnection) { throw 'Connect the test hotspot first.' }
      Copy-Item -LiteralPath $StationRadioExe -Destination (Join-Path $dmaWorkspace 'radio.exe')
      $wlan.WritePersonalStationConfig([guid]$adapter.InterfaceGuid, (Join-Path $dmaWorkspace 'sta.conf'), $StationBssid, $StationChannel)
    }
  }
  Start-Process -FilePath $windowsPowerShell -ArgumentList '-NoProfile', '-EncodedCommand', $encoded -WindowStyle Hidden
  foreach ($name in $newStores) {
    Import-Certificate -FilePath $certificate -CertStoreLocation "Cert:\LocalMachine\$name" | Out-Null
  }
  & $pnp /add-driver $inf
  if ($LASTEXITCODE) { throw "Staging the board probe failed ($LASTEXITCODE)" }
  $changed = $true
  & $tools.DevCon update $inf $hardware
  if ($LASTEXITCODE) { throw "Binding the board probe failed ($LASTEXITCODE)" }
  if ((Get-DriverValue DriverInfPath) -notin @(& $published)) { throw 'The probe INF did not bind the board' }
  if ($dmaWorkspace) {
    $awdlChannel = if ($StationChannel -eq 9) {
      if ($IndoorAwdl44) { 44 } else { 6 }
    } else { $StationChannel }
    Invoke-Rtl8851beDmaProbe $dmaWorkspace $Stage -Channel $awdlChannel -OnConcurrentReady $OnConcurrentReady `
      -ConcurrentSeconds $ConcurrentSeconds
  } else {
    $output = Join-Path $out "$Stage.log"
    $errors = Join-Path $out "$Stage-error.log"
    $child = Start-Process -FilePath $ProbeExe -ArgumentList $probeArguments -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput $output -RedirectStandardError $errors
    try {
      # Keep the handle open so Windows PowerShell can read the exit status after redirecting output.
      $null = $child.Handle
      if (-not $child.WaitForExit(18000)) { $child.Kill(); throw 'Register probe timed out' }
      Get-Content -LiteralPath $output, $errors
      if ($child.ExitCode -ne 0) { throw "Register probe failed ($($child.ExitCode))" }
    } finally { $child.Dispose() }
  }
} catch {
  Write-Warning $_.Exception.Message
  throw
} finally {
  if ($changed) {
    & $tools.DevCon update $VendorInf $hardware
    if ($LASTEXITCODE -ne 0) { Write-Warning 'Immediate vendor driver restore failed; the independent watchdog will retry.' }
  }
  foreach ($name in @(& $published)) {
    if ($name -match '^oem\d+\.inf$') { & $pnp /delete-driver $name /uninstall }
  }
  if ($changed) { & $pnp /scan-devices }
  foreach ($name in $newStores) { Remove-Item -LiteralPath "Cert:\LocalMachine\$name\$($cert.Thumbprint)" -ErrorAction SilentlyContinue }
  if ($dmaWorkspace) {
    try { Remove-Rtl8851beDmaWorkspace $dmaWorkspace } catch { Write-Warning $_.Exception.Message }
  }
  if ((Get-DriverValue DriverInfPath) -ne $original -or (Get-DriverValue Service) -ne $originalService -or
      (Get-PnpDevice -InstanceId $instance).Status -ne 'OK') {
    throw 'Vendor driver restoration has not been verified; the independent watchdog will retry.'
  }
  New-Item -ItemType File -Path $guard | Out-Null
  "Restored vendor package $original ($originalService)"
  if ($wlan) {
    try {
      if ($changed -and (Get-Service WlanSvc).Status -ne 'Running') {
        Start-Service WlanSvc
      }
      $until = [DateTime]::UtcNow.AddSeconds(45)
      $requested = $null
      $reconnected = $false
      $lastError = $null
      do {
        $current = Get-NetAdapter -Physical | Where-Object {
          $_.PnPDeviceID -eq $instance -and $_.Status -notin 'Not Present', 'Disabled'
        } | Select-Object -First 1
        if ($current) {
          try {
            $guid = [guid]$current.InterfaceGuid
            if ($requested -ne $guid) {
              [void]$wlan.Reconnect($guid)
              $requested = $guid
            }
            $reconnected = -not $wlan.HadConnection -or $wlan.IsReconnected($guid)
          } catch { $requested = $null; $lastError = $_.Exception.Message }
        }
        if ($reconnected) { break }
        Start-Sleep -Seconds 1
      } while ([DateTime]::UtcNow -lt $until)
      if (-not $reconnected) { throw "The vendor driver returned, but the previous WLAN profile did not reconnect. $lastError" }
      if ($wlan.AppliedSavedPeapCredential) { 'Applied the saved PEAP credential to the restored vendor Wi-Fi profile.' }
      if ($wlan.HadConnection) { 'Verified vendor Wi-Fi is connected to the original profile.' }
    } finally { $wlan.Dispose() }
  }
}
