# Run as administrator, after starting the receiver. Scope is only the AWDL adapter and IPv6 link-local peers.
param([Parameter(Mandatory=$true)][string]$PythonExe, [string]$RulePrefix = 'Windows AirDrop',
    [ValidateSet('awdl0','awdl1')][string]$InterfaceAlias = 'awdl0')
$ErrorActionPreference = 'Stop'
$PythonExe = (Resolve-Path -LiteralPath $PythonExe).Path
foreach ($awdlRule in @(@("$RulePrefix TCP on $InterfaceAlias",'TCP','8771'), @("$RulePrefix mDNS on $InterfaceAlias",'UDP','5353'))) {
    $awdlExisting = Get-NetFirewallRule -DisplayName $awdlRule[0] -ErrorAction SilentlyContinue
    if ($awdlExisting) {
        $awdlExisting | Get-NetFirewallApplicationFilter | Set-NetFirewallApplicationFilter -Program $PythonExe | Out-Null
    } else {
        New-NetFirewallRule -DisplayName $awdlRule[0] -Direction Inbound -Action Allow -Protocol $awdlRule[1] -LocalPort $awdlRule[2] -InterfaceAlias $InterfaceAlias -Program $PythonExe -RemoteAddress 'fe80::/10' -Profile Any | Out-Null
    }
    Write-Output "Allowed $($awdlRule[1]) $($awdlRule[2]) on $InterfaceAlias for $PythonExe"
}
