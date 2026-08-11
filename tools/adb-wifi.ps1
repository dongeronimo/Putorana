#Requires -Version 5.1
<#
.SYNOPSIS
    Coloca o adb em modo Wi-Fi para debug e deploy sem cabo.

.DESCRIPTION
    Dois caminhos chegam no mesmo lugar, um aparelho no `adb devices` com serial
    "ip:porta", e a partir dai tudo (install, logcat, Studio, Gradle) funciona
    igual ao cabo:

      setup    plugue o cabo uma vez, o script le o IP do Wi-Fi do aparelho,
               chama `adb tcpip` e conecta. Depois disso o cabo sai.
      pair     sem cabo nenhum, usando o "Depuracao sem fio" do Android 11+.
               Precisa do codigo de pareamento que a tela do aparelho mostra.

    O modo aberto pelo `setup` (`adb tcpip`) nao sobrevive a um reboot do
    aparelho: o adbd volta escutando so no USB. Depois de reiniciar o celular ou
    a rede mudar, rode `setup` de novo com o cabo, ou `pair`, que persiste o
    pareamento entre reboots (mas sorteia uma porta nova a cada vez).

.EXAMPLE
    .\tools\adb-wifi.ps1 setup
    .\tools\adb-wifi.ps1 install
    .\tools\adb-wifi.ps1 logcat
#>
[CmdletBinding()]
param(
    [Parameter(Position = 0)]
    [ValidateSet('setup', 'connect', 'pair', 'status', 'install', 'logcat', 'disconnect', 'usb', 'help')]
    [string]$Command = 'status',

    # Para `connect`: "ip" ou "ip:porta" do aparelho.
    # Para `pair`: o "IP e porta" da caixa de dialogo de pareamento, que NAO e o
    # mesmo da tela principal de depuracao sem fio.
    [string]$Endpoint,

    # Codigo de 6 digitos da caixa de pareamento. Se omitido, o script pergunta.
    [string]$PairCode,

    # Serial USB, necessario so quando tem mais de um aparelho plugado.
    [string]$Serial,

    [int]$Port = 5555,

    # Depois de parear, tenta fixar a porta com `adb tcpip` para o proximo
    # connect nao depender de ler a tela do aparelho.
    [switch]$Pin,

    [switch]$Release,
    [switch]$NoLaunch,

    # logcat: limpa o buffer antes de comecar a seguir.
    [switch]$Clear
)

$ErrorActionPreference = 'Continue'
$RepoRoot = Split-Path -Parent $PSScriptRoot
$StateFile = Join-Path $env:LOCALAPPDATA 'putorana\adb-wifi.json'

# Interfaces que tem IPv4 mas nao servem para o adb. A rmnet e a de dados
# moveis: da um IP roteavel (as vezes 192.0.0.4, do 464XLAT) que o PC nunca
# alcanca. Conectar nela e o jeito mais facil de perder meia hora.
$NonWifiInterfaces = '^(lo|rmnet|v4-rmnet|ccmni|pdp|tun|ipsec|dummy|p2p|sit|clat)'
$WifiInterfaces = '^(wlan|swlan|eth)\d*$'

function Write-Step { param([string]$Message) Write-Host "==> $Message" -ForegroundColor Cyan }
function Write-Ok { param([string]$Message) Write-Host "    $Message" -ForegroundColor Green }
function Write-Info { param([string]$Message) Write-Host "    $Message" -ForegroundColor Gray }
function Write-Warn { param([string]$Message) Write-Host "!!  $Message" -ForegroundColor Yellow }
function Fail {
    param([string]$Message, [string[]]$Hints)
    Write-Host "ERRO: $Message" -ForegroundColor Red
    foreach ($h in $Hints) { Write-Host "     $h" -ForegroundColor Yellow }
    exit 1
}

# ---------------------------------------------------------------- adb --------

function Resolve-Adb {
    $candidates = New-Object System.Collections.Generic.List[string]

    # local.properties primeiro, porque e o SDK que o Gradle usa. Se o script
    # falasse com um adb de outro SDK, o servidor que o Gradle sobe seria outro
    # e o aparelho conectado aqui nao apareceria la.
    $localProps = Join-Path $RepoRoot 'local.properties'
    if (Test-Path $localProps) {
        $match = Select-String -Path $localProps -Pattern '^\s*sdk\.dir\s*=\s*(.+)$' | Select-Object -First 1
        if ($match) {
            # local.properties e um .properties do Java: "\\" vale "\" e "\:" vale ":".
            $sdk = $match.Matches[0].Groups[1].Value.Trim()
            $sdk = $sdk -replace '\\\\', '\'
            $sdk = $sdk -replace '\\:', ':'
            $candidates.Add((Join-Path $sdk 'platform-tools\adb.exe'))
        }
    }
    foreach ($root in @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT)) {
        if ($root) { $candidates.Add((Join-Path $root 'platform-tools\adb.exe')) }
    }
    if ($env:LOCALAPPDATA) {
        $candidates.Add((Join-Path $env:LOCALAPPDATA 'Android\Sdk\platform-tools\adb.exe'))
    }
    foreach ($c in $candidates) {
        if (Test-Path $c) { return (Resolve-Path $c).Path }
    }
    $onPath = Get-Command adb.exe -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }

    Fail "nao achei o adb.exe." @(
        "Instale o Android SDK Platform Tools, ou aponte ANDROID_HOME para o SDK.",
        "Procurei em local.properties, ANDROID_HOME, ANDROID_SDK_ROOT, %LOCALAPPDATA%\Android\Sdk e no PATH."
    )
}

function Get-AdbDevices {
    $output = & $Adb devices -l
    $devices = @()
    foreach ($line in $output) {
        if ($line -match '^(\S+)\s+(device|offline|unauthorized|authorizing|no permissions)\b(.*)$') {
            $serial = $Matches[1]
            $state = $Matches[2]
            $rest = $Matches[3]
            $model = ''
            if ($rest -match 'model:(\S+)') { $model = $Matches[1] }
            $devices += [pscustomobject]@{
                Serial   = $serial
                State    = $state
                Model    = $model
                Wireless = ($serial -match ':\d+$')
            }
        }
    }
    return $devices
}

function Test-TcpPort {
    param([string]$TargetHost, [int]$TargetPort, [int]$TimeoutMs = 1500)
    $client = New-Object System.Net.Sockets.TcpClient
    try {
        $async = $client.BeginConnect($TargetHost, $TargetPort, $null, $null)
        if (-not $async.AsyncWaitHandle.WaitOne($TimeoutMs, $false)) { return $false }
        $client.EndConnect($async)
        return $true
    }
    catch { return $false }
    finally { $client.Close() }
}

# -------------------------------------------------------------- estado -------

function Save-State {
    param([string]$TargetHost, [int]$TargetPort, [string]$Model, [string]$UsbSerial)
    $dir = Split-Path -Parent $StateFile
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
    [pscustomobject]@{
        host      = $TargetHost
        port      = $TargetPort
        model     = $Model
        usbSerial = $UsbSerial
        savedAt   = (Get-Date).ToString('s')
    } | ConvertTo-Json | Out-File -FilePath $StateFile -Encoding utf8
}

function Get-State {
    if (-not (Test-Path $StateFile)) { return $null }
    try { return (Get-Content $StateFile -Raw | ConvertFrom-Json) }
    catch { return $null }
}

# -------------------------------------------------------------- aparelho -----

function Get-UsbDevice {
    $devices = @(Get-AdbDevices | Where-Object { -not $_.Wireless })
    if ($Serial) {
        $picked = $devices | Where-Object { $_.Serial -eq $Serial } | Select-Object -First 1
        if (-not $picked) { Fail "o serial '$Serial' nao esta na lista do adb." @("Rode: .\tools\adb-wifi.ps1 status") }
        return $picked
    }
    if ($devices.Count -eq 0) {
        Fail "nenhum aparelho no cabo." @(
            "Plugue o USB, ligue a depuracao USB e autorize o computador no aparelho.",
            "Sem cabo nenhum, use o pareamento: .\tools\adb-wifi.ps1 pair"
        )
    }
    if ($devices.Count -gt 1) {
        Write-Warn "mais de um aparelho no cabo:"
        foreach ($d in $devices) { Write-Info "$($d.Serial)  $($d.Model)" }
        Fail "escolha um." @("Rode de novo com -Serial <serial>")
    }
    $device = $devices[0]
    if ($device.State -ne 'device') {
        Fail "o aparelho $($device.Serial) esta em '$($device.State)'." @(
            "Se for 'unauthorized', desbloqueie a tela e aceite o dialogo de chave RSA."
        )
    }
    return $device
}

function Get-DeviceWifiIp {
    param([string]$DeviceSerial)

    $lines = & $Adb -s $DeviceSerial shell ip -o -4 addr
    $found = @()
    foreach ($line in $lines) {
        if ($line -match '^\d+:\s+(\S+)\s+inet\s+([0-9]{1,3}(?:\.[0-9]{1,3}){3})/') {
            $found += [pscustomobject]@{ Interface = $Matches[1]; Ip = $Matches[2] }
        }
    }
    $wifi = $found | Where-Object { $_.Interface -match $WifiInterfaces -and $_.Interface -notmatch $NonWifiInterfaces }
    if ($wifi) { return ($wifi | Select-Object -First 1) }

    $others = $found | Where-Object { $_.Interface -notmatch '^lo$' }
    $hints = @("Ligue o Wi-Fi do aparelho e entre na mesma rede do PC.")
    if ($others) {
        $hints += "Interfaces com IPv4 no aparelho agora: " + (($others | ForEach-Object { "$($_.Interface)=$($_.Ip)" }) -join ', ')
        $hints += "Nenhuma dessas serve: dados moveis (rmnet) nao e alcancavel a partir do PC."
    }
    Fail "o aparelho nao tem IP de Wi-Fi." $hints
}

function Test-SameSubnet {
    param([string]$DeviceIp)
    try {
        $local = @(Get-NetIPAddress -AddressFamily IPv4 -ErrorAction Stop |
            Where-Object { $_.IPAddress -ne '127.0.0.1' -and $_.PrefixOrigin -ne 'WellKnown' })
    }
    catch { return }
    if (-not $local) { return }

    $devicePrefix = ($DeviceIp -split '\.')[0..2] -join '.'
    $match = $local | Where-Object { (($_.IPAddress -split '\.')[0..2] -join '.') -eq $devicePrefix }
    if (-not $match) {
        Write-Warn "o PC nao tem endereco na faixa $devicePrefix.x, entao voces podem estar em redes diferentes."
        Write-Info ("IPs do PC: " + (($local | ForEach-Object { $_.IPAddress }) -join ', '))
        Write-Info "Se a conexao falhar, e quase sempre isso (ou isolamento de clientes no roteador)."
    }
}

function Connect-Endpoint {
    param([string]$TargetHost, [int]$TargetPort, [int]$Attempts = 6)

    $endpoint = "${TargetHost}:${TargetPort}"
    for ($i = 1; $i -le $Attempts; $i++) {
        if (Test-TcpPort -TargetHost $TargetHost -TargetPort $TargetPort -TimeoutMs 1200) {
            $result = & $Adb connect $endpoint
            Write-Info ($result -join ' ')
            # O `adb connect` sai com 0 mesmo quando falha em algumas versoes, e
            # o texto muda entre elas. A lista de aparelhos e a unica resposta
            # que vale.
            Start-Sleep -Milliseconds 400
            $live = Get-AdbDevices | Where-Object { $_.Serial -eq $endpoint -and $_.State -eq 'device' }
            if ($live) { return $true }
        }
        if ($i -lt $Attempts) {
            Write-Info "tentativa $i sem resposta em $endpoint, esperando..."
            Start-Sleep -Seconds 1
        }
    }
    return $false
}

function Get-ConnectedWirelessTarget {
    param([switch]$AutoConnect)

    $live = @(Get-AdbDevices | Where-Object { $_.Wireless -and $_.State -eq 'device' })
    if ($live.Count -eq 1) { return $live[0].Serial }
    if ($live.Count -gt 1) {
        if ($Endpoint) {
            $wanted = Format-Endpoint $Endpoint
            $picked = $live | Where-Object { $_.Serial -eq $wanted }
            if ($picked) { return $wanted }
        }
        Write-Warn "mais de um aparelho sem fio conectado:"
        foreach ($d in $live) { Write-Info "$($d.Serial)  $($d.Model)" }
        Fail "escolha um." @("Rode de novo com -Endpoint <ip:porta>")
    }
    if (-not $AutoConnect) { return $null }

    Write-Step "nenhum aparelho sem fio conectado, tentando reconectar"
    Invoke-Connect
    $live = @(Get-AdbDevices | Where-Object { $_.Wireless -and $_.State -eq 'device' })
    if ($live.Count -ge 1) { return $live[0].Serial }
    return $null
}

function Format-Endpoint {
    param([string]$Value)
    if ($Value -match ':\d+$') { return $Value }
    return "${Value}:${Port}"
}

function Get-ApplicationId {
    $gradleFile = Join-Path $RepoRoot 'app\build.gradle.kts'
    if (Test-Path $gradleFile) {
        $match = Select-String -Path $gradleFile -Pattern 'applicationId\s*=\s*"([^"]+)"' | Select-Object -First 1
        if ($match) { return $match.Matches[0].Groups[1].Value }
    }
    return 'dev.dongeronimo.arreconstructor'
}

# -------------------------------------------------------------- comandos -----

function Invoke-Setup {
    Write-Step "procurando o aparelho no cabo"
    $device = Get-UsbDevice
    Write-Ok "$($device.Serial)  $($device.Model)"

    Write-Step "lendo o IP do Wi-Fi do aparelho"
    $net = Get-DeviceWifiIp -DeviceSerial $device.Serial
    Write-Ok "$($net.Interface) = $($net.Ip)"
    Test-SameSubnet -DeviceIp $net.Ip

    Write-Step "abrindo o adbd na porta $Port"
    $result = & $Adb -s $device.Serial tcpip $Port
    Write-Info ($result -join ' ')

    Write-Step "conectando em $($net.Ip):$Port"
    if (-not (Connect-Endpoint -TargetHost $net.Ip -TargetPort $Port)) {
        Fail "nao consegui conectar em $($net.Ip):$Port." @(
            "PC e aparelho estao na mesma rede? Rede de convidados costuma isolar clientes.",
            "Algumas redes corporativas bloqueiam trafego entre clientes, ai nao tem jeito.",
            "Tente de novo: as vezes o adbd demora mais que os 6 segundos que espero."
        )
    }
    Save-State -TargetHost $net.Ip -TargetPort $Port -Model $device.Model -UsbSerial $device.Serial
    Write-Ok "conectado em $($net.Ip):$Port"
    Write-Host ""
    Write-Info "Pode tirar o cabo. O Studio e o Gradle enxergam o aparelho normalmente."
    Write-Info "Para reconectar depois (sem cabo): .\tools\adb-wifi.ps1 connect"
    Write-Info "Isso cai se o aparelho reiniciar ou trocar de IP. Ai e cabo e setup de novo,"
    Write-Info "ou 'pair', que sobrevive a reboot."
}

function Invoke-Connect {
    $target = $null
    if ($Endpoint) {
        $target = Format-Endpoint $Endpoint
    }
    else {
        $state = Get-State
        if (-not $state) {
            Fail "nao tenho endereco salvo." @(
                "Rode uma vez com o cabo: .\tools\adb-wifi.ps1 setup",
                "Ou passe o endereco na mao: .\tools\adb-wifi.ps1 connect -Endpoint 192.168.0.10:5555"
            )
        }
        $target = "$($state.host):$($state.port)"
        Write-Info "usando o endereco salvo ($($state.model), guardado em $($state.savedAt))"
    }

    $parts = $target -split ':'
    Write-Step "conectando em $target"
    if (Connect-Endpoint -TargetHost $parts[0] -TargetPort ([int]$parts[1]) -Attempts 3) {
        Write-Ok "conectado em $target"
        return
    }
    Fail "nao respondeu em $target." @(
        "O aparelho reiniciou? O modo tcpip morre no reboot: plugue o cabo e rode 'setup'.",
        "Trocou de IP (DHCP) ou de rede? Mesma coisa, rode 'setup' com o cabo.",
        "Wi-Fi desligado ou tela apagada com Wi-Fi dormindo tambem derruba."
    )
}

function Invoke-Pair {
    Write-Step "pareamento sem fio (Android 11+)"
    Write-Info "No aparelho: Opcoes do desenvolvedor > Depuracao sem fio > Parear aparelho com codigo."
    Write-Info "Essa tela mostra um IP e porta SO dela, diferente da porta da tela anterior."

    $pairEndpoint = $Endpoint
    if (-not $pairEndpoint) { $pairEndpoint = Read-Host "IP e porta do pareamento (ex: 192.168.0.10:41234)" }
    if ($pairEndpoint -notmatch ':\d+$') { Fail "o endereco de pareamento precisa da porta: ip:porta." }

    $code = $PairCode
    if (-not $code) { $code = Read-Host "Codigo de 6 digitos" }

    Write-Step "pareando com $pairEndpoint"
    $result = & $Adb pair $pairEndpoint $code
    Write-Info ($result -join ' ')
    # -match sobre array filtra elementos em vez de devolver booleano, entao a
    # comparacao tem que ser sobre a saida ja achatada.
    if (($result -join ' ') -notmatch 'Successfully paired') {
        Fail "o pareamento falhou." @(
            "O codigo e a porta expiram junto com a caixa de dialogo: abra de novo e repita.",
            "IP e porta sao os da caixa de pareamento, nao os da tela principal."
        )
    }
    Write-Ok "pareado"

    $deviceIp = ($pairEndpoint -split ':')[0]
    $connectPort = $null

    # A porta de conexao nao e a de pareamento. O mDNS sabe qual e, quando
    # funciona: no Windows ele depende do backend openscreen e da rede deixar
    # multicast passar, entao isso e uma tentativa, nao uma garantia.
    Write-Step "procurando a porta de conexao via mDNS"
    $env:ADB_MDNS_OPENSCREEN = '1'
    $services = & $Adb mdns services
    foreach ($line in $services) {
        if ($line -match '_adb-tls-connect\._tcp.*?(\d{1,3}(?:\.\d{1,3}){3}):(\d+)') {
            if ($Matches[1] -eq $deviceIp) { $connectPort = [int]$Matches[2]; break }
        }
    }
    if ($connectPort) {
        Write-Ok "mDNS achou a porta $connectPort"
    }
    else {
        Write-Info "mDNS nao achou nada (normal no Windows)."
        $manual = Read-Host "Porta que a tela 'Depuracao sem fio' mostra em '$deviceIp' (Enter para tentar $Port)"
        if ($manual) { $connectPort = [int]$manual } else { $connectPort = $Port }
    }

    Write-Step "conectando em ${deviceIp}:${connectPort}"
    if (-not (Connect-Endpoint -TargetHost $deviceIp -TargetPort $connectPort -Attempts 3)) {
        Fail "pareou mas nao conectou em ${deviceIp}:${connectPort}." @(
            "A porta da tela principal muda quando a depuracao sem fio e desligada e religada.",
            "Confira o numero depois dos dois pontos na tela do aparelho e rode:",
            "  .\tools\adb-wifi.ps1 connect -Endpoint ${deviceIp}:<porta>"
        )
    }
    Write-Ok "conectado em ${deviceIp}:${connectPort}"
    Save-State -TargetHost $deviceIp -TargetPort $connectPort -Model '' -UsbSerial ''

    if ($Pin) {
        # `tcpip` sobre a propria conexao sem fio: o adbd reinicia numa porta
        # fixa, o que evita ter que ler a tela do aparelho toda vez. Derruba a
        # sessao atual enquanto reinicia, e nem todo aparelho aceita. Se falhar,
        # o pareamento continua valendo.
        Write-Step "fixando a porta $Port"
        $result = & $Adb -s "${deviceIp}:${connectPort}" tcpip $Port
        Write-Info ($result -join ' ')
        if (Connect-Endpoint -TargetHost $deviceIp -TargetPort $Port) {
            Save-State -TargetHost $deviceIp -TargetPort $Port -Model '' -UsbSerial ''
            Write-Ok "agora responde em ${deviceIp}:${Port}, ate o proximo reboot"
        }
        else {
            Write-Warn "nao consegui fixar a porta. O pareamento continua valendo."
        }
    }
}

function Invoke-Status {
    Write-Step "adb"
    Write-Info $Adb
    $version = & $Adb version | Select-Object -First 2
    foreach ($v in $version) { Write-Info $v }

    Write-Step "aparelhos"
    $devices = Get-AdbDevices
    if (-not $devices) {
        Write-Info "nenhum."
    }
    foreach ($d in $devices) {
        $kind = if ($d.Wireless) { 'wifi ' } else { 'cabo ' }
        $color = if ($d.State -eq 'device') { 'Green' } else { 'Yellow' }
        Write-Host ("    $kind $($d.Serial)  $($d.State)  $($d.Model)") -ForegroundColor $color
    }

    Write-Step "endereco salvo"
    $state = Get-State
    if (-not $state) {
        Write-Info "nenhum. Rode 'setup' com o cabo plugado."
    }
    else {
        $endpointText = "$($state.host):$($state.port)"
        Write-Info "$endpointText  ($($state.model), $($state.savedAt))"
        if (Test-TcpPort -TargetHost $state.host -TargetPort ([int]$state.port)) {
            Write-Ok "a porta responde"
        }
        else {
            Write-Warn "a porta nao responde agora"
        }
    }
}

function Invoke-Install {
    $target = Get-ConnectedWirelessTarget -AutoConnect
    if (-not $target) { Fail "sem aparelho sem fio conectado." @("Rode: .\tools\adb-wifi.ps1 setup") }
    Write-Step "instalando em $target"

    $task = if ($Release) { ':app:installRelease' } else { ':app:installDebug' }
    if ($Release) {
        Write-Warn "o modulo nao tem signingConfig de release, entao essa task provavelmente falha na assinatura."
    }

    # ANDROID_SERIAL e o que decide o alvo do install do AGP. Sem isso, com dois
    # aparelhos visiveis, o Gradle instala nos dois.
    $previous = $env:ANDROID_SERIAL
    $env:ANDROID_SERIAL = $target
    try {
        $gradlew = Join-Path $RepoRoot 'gradlew.bat'
        & $gradlew $task
        $code = $LASTEXITCODE
    }
    finally {
        $env:ANDROID_SERIAL = $previous
    }
    if ($code -ne 0) { Fail "o Gradle saiu com codigo $code." }
    Write-Ok "instalado"

    if ($NoLaunch) { return }
    $package = Get-ApplicationId
    $activity = "$package/.MainActivity"
    $resolved = & $Adb -s $target shell cmd package resolve-activity --brief $package
    if ($resolved) {
        $last = ($resolved | Where-Object { $_ -match '/' } | Select-Object -Last 1)
        if ($last) { $activity = $last.Trim() }
    }
    Write-Step "abrindo $activity"
    $result = & $Adb -s $target shell am start -n $activity
    Write-Info ($result -join ' ')
}

function Invoke-Logcat {
    $target = Get-ConnectedWirelessTarget -AutoConnect
    if (-not $target) { Fail "sem aparelho sem fio conectado." @("Rode: .\tools\adb-wifi.ps1 setup") }

    if ($Clear) { & $Adb -s $target logcat -c }

    $package = Get-ApplicationId
    # $pid seria a variavel automatica do proprio PowerShell, que e somente leitura.
    $appPid = (& $Adb -s $target shell pidof -s $package | Select-Object -First 1)
    if ($appPid -match '^\d+$') {
        $appPid = $appPid.Trim()
        Write-Step "seguindo o log de $package (pid $appPid). Ctrl+C para sair."
        & $Adb -s $target logcat "--pid=$appPid" -v color
    }
    else {
        Write-Warn "$package nao esta rodando, entao vai sair o log inteiro."
        Write-Step "Ctrl+C para sair."
        & $Adb -s $target logcat -v color
    }
}

function Invoke-Disconnect {
    if ($Endpoint) {
        $target = Format-Endpoint $Endpoint
        Write-Step "desconectando $target"
        Write-Info ((& $Adb disconnect $target) -join ' ')
    }
    else {
        Write-Step "desconectando tudo que e sem fio"
        Write-Info ((& $Adb disconnect) -join ' ')
    }
}

function Invoke-Usb {
    Write-Step "voltando o adbd para USB"
    $device = Get-UsbDevice
    Write-Info ((& $Adb -s $device.Serial usb) -join ' ')
    & $Adb disconnect | Out-Null
    Write-Ok "modo cabo"
}

function Invoke-Help {
    Write-Host @"
adb-wifi.ps1, debug e deploy sem cabo neste projeto.

  setup        Com o cabo plugado uma vez: le o IP do Wi-Fi, abre o adbd na
               porta $Port, conecta e salva o endereco. Depois o cabo sai.
  connect      Reconecta no ultimo endereco salvo, sem cabo.
               -Endpoint 192.168.0.10:5555 para forcar outro.
  pair         Pareia pelo codigo da "Depuracao sem fio", sem cabo nenhum.
               -Pin tenta fixar a porta $Port depois de parear.
  status       Mostra o adb, os aparelhos e se o endereco salvo responde.
  install      gradlew :app:installDebug mirando o aparelho sem fio, e abre a
               activity. -Release para installRelease, -NoLaunch para so instalar.
  logcat       Segue o log filtrado pelo pid do app. -Clear limpa o buffer antes.
  disconnect   Derruba a conexao sem fio (todas, ou a de -Endpoint).
  usb          Devolve o adbd para o modo cabo.

Opcoes: -Endpoint -PairCode -Serial -Port -Pin -Release -NoLaunch -Clear

O que nao sobrevive a um reboot do aparelho: o modo aberto pelo 'setup'. O
pareamento do 'pair' sobrevive, mas a porta muda. Trocar de rede ou pegar outro
IP no DHCP tambem derruba, e ai 'connect' falha e 'setup' resolve.
"@ -ForegroundColor Gray
}

# ---------------------------------------------------------------- main -------

$Adb = Resolve-Adb

switch ($Command) {
    'setup' { Invoke-Setup }
    'connect' { Invoke-Connect }
    'pair' { Invoke-Pair }
    'status' { Invoke-Status }
    'install' { Invoke-Install }
    'logcat' { Invoke-Logcat }
    'disconnect' { Invoke-Disconnect }
    'usb' { Invoke-Usb }
    'help' { Invoke-Help }
}
