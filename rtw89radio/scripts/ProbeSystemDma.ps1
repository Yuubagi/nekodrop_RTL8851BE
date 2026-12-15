# SPDX-License-Identifier: GPL-2.0-only
# AWE pages need SeLockMemoryPrivilege. Use a temporary LocalSystem probe
# instead of adding that right to the interactive user or rebooting the PC.

function New-Rtl8851beDmaWorkspace([string]$ProbeExe, [string]$FirmwarePath) {
  $parent = (Resolve-Path -LiteralPath $env:ProgramData).Path
  $path = Join-Path $parent ("NekoDrop-RTL8851BE-" + [guid]::NewGuid().ToString('N'))
  $acl = New-Object Security.AccessControl.DirectorySecurity
  $acl.SetAccessRuleProtection($true, $false)
  $inherit = [Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [Security.AccessControl.InheritanceFlags]::ObjectInherit
  foreach ($sid in 'S-1-5-18', 'S-1-5-32-544') {
    $identity = [Security.Principal.SecurityIdentifier]::new($sid)
    $rule = [Security.AccessControl.FileSystemAccessRule]::new($identity, 'FullControl', $inherit, 'None', 'Allow')
    $acl.AddAccessRule($rule)
  }
  [void][IO.Directory]::CreateDirectory($path, $acl)
  try {
    Copy-Item -LiteralPath $ProbeExe -Destination (Join-Path $path 'probe.exe')
    foreach ($name in 'rtw8851b_fw-1.bin', 'rtw8851b_fw.bin') {
      Copy-Item -LiteralPath (Join-Path $FirmwarePath $name) -Destination $path
    }
    return $path
  } catch {
    Remove-Rtl8851beDmaWorkspace $path
    throw
  }
}

function Remove-Rtl8851beDmaWorkspace([string]$Path) {
  $parent = (Resolve-Path -LiteralPath $env:ProgramData).Path
  $resolved = (Resolve-Path -LiteralPath $Path).Path
  if ((Split-Path -Parent $resolved) -ne $parent -or (Split-Path -Leaf $resolved) -notmatch '^NekoDrop-RTL8851BE-[0-9a-f]{32}$') {
    throw 'Refusing to clean a path outside the temporary RTL8851BE workspace.'
  }
  foreach ($name in 'probe.exe', 'radio.exe', 'sta.conf', 'rtw8851b_fw-1.bin', 'rtw8851b_fw.bin', 'output.txt', 'exit.txt', 'ready.txt', 'stop.txt') {
    $file = Join-Path $resolved $name
    if (Test-Path -LiteralPath $file -PathType Leaf) { Remove-Item -LiteralPath $file -Force }
  }
  [IO.Directory]::Delete($resolved)
}

function Invoke-Rtl8851beDmaProbe([string]$Workspace, [ValidateSet('dma-check', 'firmware', 'jp-tx', 'jp-radio-link', 'jp-indoor-radio-link', 'concurrent')][string]$Mode,
                                  [int]$Channel = 6, [scriptblock]$OnConcurrentReady,
                                  [ValidateRange(60,240)][int]$ConcurrentSeconds = 100) {
  $taskName = Split-Path -Leaf $Workspace
  $exe = Join-Path $Workspace 'probe.exe'
  $output = Join-Path $Workspace 'output.txt'
  $exitFile = Join-Path $Workspace 'exit.txt'
  $readyFile = Join-Path $Workspace 'ready.txt'
  $stopFile = Join-Path $Workspace 'stop.txt'
  Remove-Item -LiteralPath $exitFile -ErrorAction SilentlyContinue
  $arguments = @($exe, $Workspace, $output, $exitFile) | ForEach-Object { "'" + $_.Replace("'", "''") + "'" }
  if ($Mode -eq 'concurrent') {
    $radio = Join-Path $Workspace 'radio.exe'
    $config = Join-Path $Workspace 'sta.conf'
    $commandArgs = @($radio, $Workspace, $config, $output, $exitFile, $Channel, $readyFile, $stopFile, $ConcurrentSeconds) |
      ForEach-Object { "'" + ([string]$_).Replace("'", "''") + "'" }
    $command = @'
$ErrorActionPreference = 'Stop'
$p = [Diagnostics.Process]::new()
$p.StartInfo.FileName = {0}
$p.StartInfo.Arguments = ({5} + ' --rtl8851be --country JP --width 20 --fw-dir "' + {1} + '" --sta-config "' + {2} + '"')
$p.StartInfo.UseShellExecute = $false
$p.StartInfo.CreateNoWindow = $true
$p.StartInfo.RedirectStandardInput = $true
$p.StartInfo.RedirectStandardOutput = $true
$p.StartInfo.RedirectStandardError = $true
$result = 1
$started = $false
try {{
  [void]$p.Start()
  $started = $true
  $err = $p.StandardError.ReadToEndAsync()
  $until = [DateTime]::UtcNow.AddSeconds({8})
  $quit = $false
  $next = $p.StandardOutput.ReadLineAsync()
  while ($true) {{
    if ($next.Wait(150)) {{
      $line = $next.Result
      if ($null -eq $line) {{ break }}
      Add-Content -LiteralPath {3} -Value $line -Encoding utf8
      if ($line -match 'ready on channel') {{
        Remove-Item -LiteralPath {2} -Force
        [IO.File]::WriteAllText({6}, 'ready')
      }}
      $next = $p.StandardOutput.ReadLineAsync()
    }}
    if (-not $quit -and ([DateTime]::UtcNow -ge $until -or (Test-Path -LiteralPath {7}))) {{
      $p.StandardInput.WriteLine('quit')
      $p.StandardInput.Flush()
      $quit = $true
      $until = [DateTime]::UtcNow
    }}
    if ([DateTime]::UtcNow -ge $until.AddSeconds(8)) {{ break }}
  }}
  if (-not $p.WaitForExit(1000)) {{ $p.Kill(); $p.WaitForExit() }}
  $result = $p.ExitCode
  if ($err.Status -eq 'RanToCompletion') {{ Add-Content -LiteralPath {3} -Value $err.Result -Encoding utf8 }}
}} finally {{
  if ($started -and -not $p.HasExited) {{ $p.Kill(); $p.WaitForExit() }}
  if (Test-Path -LiteralPath {2} -PathType Leaf) {{ Remove-Item -LiteralPath {2} -Force }}
  $p.Dispose()
  [IO.File]::WriteAllText({4}, [string]$result)
}}
'@ -f $commandArgs
  } else {
    $parameters = if ($Mode -eq 'dma-check') { 'rtl8851be-dma-check' } else { "rtl8851be-$Mode {1}" }
    $command = ('& {{ & {0} ' + $parameters + ' *> {2}; [IO.File]::WriteAllText({3}, [string]$LASTEXITCODE) }}') -f $arguments
  }
  $encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($command))
  $action = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\WindowsPowerShell\v1.0\powershell.exe" `
      -Argument "-NoProfile -NonInteractive -EncodedCommand $encoded"
  $limit = if ($Mode -eq 'concurrent') { $ConcurrentSeconds + 15 } elseif ($Mode -like 'jp-*-link') { 220 } else { 40 }
  $settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
      -ExecutionTimeLimit (New-TimeSpan -Seconds $limit)
  Register-ScheduledTask -TaskName $taskName -Action $action -Settings $settings -User 'SYSTEM' -RunLevel Highest | Out-Null
  try {
    Start-ScheduledTask -TaskName $taskName
    $until = [DateTime]::UtcNow.AddSeconds($limit + 2)
    $ready = $false
    $tapVerified = $false
    $nextTapCheck = [DateTime]::UtcNow
    while (-not (Test-Path -LiteralPath $exitFile)) {
      if ([DateTime]::UtcNow -ge $until) { throw "RTL8851BE $Mode SYSTEM probe timed out" }
      if ($OnConcurrentReady -and -not $ready -and (Test-Path -LiteralPath $readyFile)) {
        $ready = $true
        & $OnConcurrentReady
      }
      if ($ready -and -not $tapVerified -and [DateTime]::UtcNow -ge $nextTapCheck) {
        $nextTapCheck = [DateTime]::UtcNow.AddSeconds(3)
        $ip = Get-NetIPAddress -InterfaceAlias nekodrop -AddressFamily IPv4 -ErrorAction SilentlyContinue |
          Where-Object { $_.PrefixOrigin -eq 'Dhcp' -and $_.AddressState -eq 'Preferred' } | Select-Object -First 1
        if ($ip) {
          $route = Get-NetRoute -InterfaceIndex $ip.InterfaceIndex -AddressFamily IPv4 `
            -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue | Select-Object -First 1
          if ($route) {
            'TAP has a DHCP IPv4 address and default gateway while the AWDL client is running.'
            $tapVerified = $true
          }
        }
      }
      Start-Sleep -Milliseconds 200
    }
    Get-Content -LiteralPath $output
    $status = [IO.File]::ReadAllText($exitFile)
    if ($status -ne '0') { throw "RTL8851BE $Mode probe failed (exit $status)" }
  } finally {
    if ($Mode -eq 'concurrent' -and -not (Test-Path -LiteralPath $exitFile)) {
      [IO.File]::WriteAllText($stopFile, 'quit')
      $stopDeadline = [DateTime]::UtcNow.AddSeconds(12)
      while (-not (Test-Path -LiteralPath $exitFile) -and [DateTime]::UtcNow -lt $stopDeadline) {
        Start-Sleep -Milliseconds 250
      }
    }
    if (-not (Test-Path -LiteralPath $exitFile)) {
      Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    }
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
  }
}
