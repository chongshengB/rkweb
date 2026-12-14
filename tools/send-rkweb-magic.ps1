<#
.SYNOPSIS
    Send an RKWEB1 magic UDP broadcast to boot the RK3588 board into the
    in-U-Boot web flasher.

.DESCRIPTION
    The board, during every boot, brings up Ethernet after the key window and
    listens for a UDP broadcast packet on port 7777.  When it receives
    "RKWEB1" (or "RKWEB1:<mac>" for a single board), it enters the web
    flasher.  This script repeats the broadcast so the packet is caught even
    if the board is still doing DHCP when you start it.

    The board does NOT need a valid DHCP address: if DHCP fails it falls back
    to a link-local address and still receives the limited broadcast.

    Workflow: start this script FIRST, then power on / reboot the board.

    Usage:
      powershell -ExecutionPolicy Bypass -File .\send-rkweb-magic.ps1
      powershell -ExecutionPolicy Bypass -File .\send-rkweb-magic.ps1 -Mac 02:70:01:00:54:58
      powershell -ExecutionPolicy Bypass -File .\send-rkweb-magic.ps1 -Seconds 60
      powershell -ExecutionPolicy Bypass -File .\send-rkweb-magic.ps1 -LocalIp <your-pc-ip>

    The board replies with "RKWEB-ACK:<ip>" if the Windows firewall allows
    inbound UDP; the reply is only informational.
#>
param(
    [string]$Mac = "",
    [int]$Seconds = 60,
    [int]$IntervalMs = 500,
    [int]$Port = 7777,
    [string]$LocalIp = "",
    [string]$Broadcast = "255.255.255.255"
)

$ErrorActionPreference = "Stop"

$payload = "RKWEB1"
if ($Mac.Trim()) {
    $payload += ":" + $Mac.Trim()
}
$bytes = [System.Text.Encoding]::ASCII.GetBytes($payload)

# ---------------------------------------------------------------------------
# Enumerate usable IPv4 addresses.  One bound socket per NIC so the limited
# broadcast really egresses every connected interface (multi-NIC / VPN /
# WiFi + Ethernet machines otherwise send out the wrong adapter).
# ---------------------------------------------------------------------------
$targets = New-Object System.Collections.ArrayList

if ($LocalIp.Trim()) {
    [void]$targets.Add([pscustomobject]@{
        Ip   = [System.Net.IPAddress]::Parse($LocalIp.Trim())
        Mask = [System.Net.IPAddress]::Parse("255.255.255.0")
    })
} else {
    $ifaces = [System.Net.NetworkInformation.NetworkInterface]::GetAllNetworkInterfaces()
    foreach ($ni in $ifaces) {
        if ($ni.OperationalStatus -ne [System.Net.NetworkInformation.OperationalStatus]::Up) { continue }
        if ($ni.NetworkInterfaceType -eq [System.Net.NetworkInformation.NetworkInterfaceType]::Loopback) { continue }
        foreach ($ua in $ni.GetIPProperties().UnicastAddresses) {
            if ($ua.Address.AddressFamily -ne [System.Net.Sockets.AddressFamily]::InterNetwork) { continue }
            if ($ua.Address.ToString().StartsWith("169.254.")) { continue }
            [void]$targets.Add([pscustomobject]@{ Ip = $ua.Address; Mask = $ua.IPv4Mask })
        }
    }
}

if ($targets.Count -eq 0) {
    throw "No usable IPv4 address found. Use -LocalIp to force one."
}

function Get-DirectedBroadcast {
    param([System.Net.IPAddress]$Ip, [System.Net.IPAddress]$Mask)
    $b = $Ip.GetAddressBytes()
    $m = $Mask.GetAddressBytes()
    for ($i = 0; $i -lt 4; $i++) {
        $b[$i] = [byte]($b[$i] -bor ((-bnot $m[$i]) -band 0xFF))
    }
    return [System.Net.IPAddress]::new($b)
}

$sockets = @()
foreach ($t in $targets) {
    $localEp = New-Object System.Net.IPEndPoint($t.Ip, 0)
    $client = New-Object System.Net.Sockets.UdpClient($localEp)
    $client.EnableBroadcast = $true
    $client.Client.ReceiveTimeout = 100
    $directed = Get-DirectedBroadcast -Ip $t.Ip -Mask $t.Mask
    $sockets += [pscustomobject]@{
        Ip       = $t.Ip
        Client   = $client
        Limited  = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Parse($Broadcast), $Port)
        Directed = New-Object System.Net.IPEndPoint($directed, $Port)
    }
    Write-Host ("  local NIC : {0}  (directed broadcast {1})" -f $t.Ip, $directed)
}

Write-Host "RKWEB magic sender"
Write-Host ("  payload  : {0}" -f $payload)
Write-Host ("  port     : UDP {0}" -f $Port)
Write-Host ("  repeat   : every {0} ms for {1} s" -f $IntervalMs, $Seconds)
Write-Host "  >>> Now power on / reboot the board. Waiting for ACK ..."

$deadline = (Get-Date).AddSeconds($Seconds)
$gotAck = $false
$seenAck = @{}

while ((Get-Date) -lt $deadline) {
    # Send on every NIC: limited broadcast + subnet-directed broadcast.
    foreach ($s in $sockets) {
        try {
            [void]$s.Client.Send($bytes, $bytes.Length, $s.Limited)
        } catch { }
        try {
            [void]$s.Client.Send($bytes, $bytes.Length, $s.Directed)
        } catch { }
    }

    # ACK comes back to the source port of the send socket, so receive on
    # the SAME socket that sent the packet.
    foreach ($s in $sockets) {
        while ($s.Client.Available -gt 0) {
            $ep = New-Object System.Net.IPEndPoint([System.Net.IPAddress]::Any, 0)
            $data = $s.Client.Receive([ref]$ep)
            $msg = [System.Text.Encoding]::ASCII.GetString($data)
            if ($msg -like "RKWEB-ACK:*") {
                $gotAck = $true
                $key = "{0}:{1}" -f $ep.Address, $ep.Port
                if (-not $seenAck.ContainsKey($key)) {
                    $seenAck[$key] = $true
                    Write-Host ("  ACK from {0} via {1}: {2}" -f $ep.Address, $s.Ip, $msg) -ForegroundColor Green
                }
            }
        }
    }

    Start-Sleep -Milliseconds $IntervalMs
}

if ($gotAck) {
    Write-Host "Board answered; it should enter the web flasher." -ForegroundColor Green
} else {
    Write-Host "No ACK received. The board may still be booting, or the Windows firewall blocked the inbound reply (sending still works - watch the board screen)." -ForegroundColor Yellow
}

foreach ($s in $sockets) { $s.Client.Close() }
