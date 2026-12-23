# Caracal Setup Script
# This script orchestrates the installation and uninstallation of Caracal
# Usage: caracal-setup.ps1 -Action [install|uninstall] [-Silent]

param(
    [Parameter(Mandatory=$false)]
    [ValidateSet(
            "install",
            "uninstall"
    )]
    [string]$Action,

    [Parameter(Mandatory=$false)]
    [switch]$Silent
)

# Set preference variables for output streams
$InformationPreference = 'Continue'

# Function to write output to both console (with color/stream) and log file (without color)
function Write-LogMessage {
    [Diagnostics.CodeAnalysis.SuppressMessageAttribute('PSAvoidUsingWriteHost', '',
        Justification='Write-Host is required for colored output')]
    param(
        [Parameter(Mandatory=$true)]
        [AllowEmptyString()]
        [string]$Message,

        [Parameter(Mandatory=$false)]
        [ValidateSet(
                'Debug',
                'Error',
                'Information',
                'Step',
                'Success',
                'Verbose',
                'Warning'
        )]
        [string]$Level = 'Information',

        [Parameter(Mandatory=$false)]
        [ValidateSet(
                'Black',
                'Blue',
                'Cyan',
                'DarkGray',
                'Gray',
                'Green',
                'Magenta',
                'Red',
                'White',
                'Yellow'
        )]
        [string]$Color = $null,

        [Parameter(Mandatory=$false)]
        [switch]$NoTimestamp,

        [Parameter(Mandatory=$false)]
        [switch]$NoLogFile
    )

    # Map levels to colors and output streams
    $levelConfig = @{
        'Debug' = @{ DefaultColor = 'DarkGray'; Stream = 'Debug'; Emoji = ''; LogLevel = 'DEBUG' }
        'Error' = @{ DefaultColor = 'Red'; Stream = 'Error'; Emoji = '✗'; LogLevel = 'ERROR' }
        'Information' = @{ DefaultColor = $null; Stream = 'Host'; Emoji = ''; LogLevel = 'INFO' }
        'Step' = @{ DefaultColor = 'Cyan'; Stream = 'Host'; Emoji = '==>'; LogLevel = 'INFO' }
        'Success' = @{ DefaultColor = 'Green'; Stream = 'Host'; Emoji = '✓'; LogLevel = 'INFO' }
        'Verbose' = @{ DefaultColor = 'DarkGray'; Stream = 'Verbose'; Emoji = ''; LogLevel = 'VERBOSE' }
        'Warning' = @{ DefaultColor = 'Yellow'; Stream = 'Warning'; Emoji = '⚠'; LogLevel = 'WARN' }
    }

    $config = $levelConfig[$Level]

    # Use custom color if specified, otherwise use default color for the level
    $displayColor = if ($Color) { $Color } else { $config.DefaultColor }

    # Write to appropriate output stream with color
    switch ($config.Stream) {
        'Debug' {
            Write-Debug $Message
        }
        'Error' {
            Write-Error $Message
        }
        'Host' {
            if ($null -ne $displayColor) {
                Write-Host "$($config.Emoji) $Message" -ForegroundColor $displayColor
            } else {
                Write-Host "$($config.Emoji) $Message"
            }
        }
        'Information' {
            Write-Information $Message
        }
        'Verbose' {
            Write-Verbose $Message
        }
        'Warning' {
            Write-Warning $Message
        }
        default {
            Write-Information $Message
        }
    }

    # Write to log file without color codes (only if LogPath exists and not disabled)
    if ($script:LogPath -and -not $NoLogFile) {
        try {
            # Format log entry with timestamp and level
            if ($NoTimestamp) {
                $logEntry = $Message
            } else {
                $timestamp = Get-Date -Format 'yyyy-MM-dd HH:mm:ss'
                $logEntry = "[$timestamp] [$($config.LogLevel)] $Message"
            }

            $logEntry | Out-File `
                -FilePath $script:LogPath `
                -Append `
                -Encoding UTF8
        } catch {
            # Avoid infinite recursion - use Write-Verbose directly
            Write-Verbose "Could not write to log file: $($_.Exception.Message)"
        }
    }
}

# Function to print a separator bar
function Write-Bar {
    param(
        [string]$Level = 'Information',
        [int]$Length = 63,
        [string]$Color = $null,
        [switch]$NoTimestamp
    )
    $bar = "=" * $Length
    if ($Color) {
        Write-LogMessage -Message $bar -Level $Level -Color $Color -NoTimestamp:$NoTimestamp
    } else {
        Write-LogMessage -Message $bar -Level $Level -NoTimestamp:$NoTimestamp
    }
}

# Function to print text framed by bars
function Write-FramedText {
    param(
        [string]$Message,
        [string]$Level = 'Information',
        [int]$BarLength = 63,
        [string]$Color = $null,
        [switch]$NoTimestamp,
        [switch]$NoCenter
    )

    # Center the message if NoCenter is not specified
    $displayMessage = $Message
    if (-not $NoCenter) {
        $messageLength = $Message.Trim().Length

        if ($messageLength -lt $BarLength) {
            $totalPadding = $BarLength - $messageLength
            $leftPadding = [Math]::Floor($totalPadding / 2)
            $displayMessage = (' ' * $leftPadding) + $Message.Trim()
        } else {
            $displayMessage = $Message.Trim()
        }
    }

    if ($Color) {
        Write-Bar -Level $Level -Length $BarLength -Color $Color -NoTimestamp:$NoTimestamp
        Write-LogMessage -Message $displayMessage -Level $Level -Color $Color -NoTimestamp:$NoTimestamp
        Write-Bar -Level $Level -Length $BarLength -Color $Color -NoTimestamp:$NoTimestamp
    } else {
        Write-Bar -Level $Level -Length $BarLength -NoTimestamp:$NoTimestamp
        Write-LogMessage -Message $displayMessage -Level $Level -NoTimestamp:$NoTimestamp
        Write-Bar -Level $Level -Length $BarLength -NoTimestamp:$NoTimestamp
    }
}

# Function to write to log file (helper function)
function Write-LogFile {
    param(
        [string[]]$Lines
    )
    if ($script:LogPath) {
        try {
            foreach ($line in $Lines) {
                $line | Out-File `
                    -FilePath $script:LogPath `
                    -Append `
                    -Encoding UTF8
            }
        } catch {
            Write-Warning "Failed to write to log file: $($_.Exception.Message)"
        }
    }
}

# If Action is not provided, prompt the user
if (-not $Action) {
    Write-Information ""
    Write-FramedText -Message "🔅 Caracal Setup Script" -Level "Information" -Color "Cyan"
    Write-Information ""
    Write-LogMessage -Message "Please select an action:" -Level "Information" -Color "Yellow"
    Write-LogMessage -Message "  1. Install Caracal" -Level "Information" -Color "Green"
    Write-LogMessage -Message "  2. Uninstall Caracal" -Level "Information" -Color "Red"
    Write-Information ""

    $validChoice = $false
    while (-not $validChoice) {
        $choice = Read-Host "Enter your choice (1 or 2)"

        switch ($choice) {
            "1" {
                $Action = "install"
                $validChoice = $true
            }
            "2" {
                $Action = "uninstall"
                $validChoice = $true
            }
            default {
                Write-Warning "Invalid choice. Please select 1 or 2."
                Write-Information ""
            }
        }
    }
    Write-Information ""
}

# Check if running as administrator, if not, relaunch with elevation
$currentPrincipal = New-Object `
        Security.Principal.WindowsPrincipal([Security.Principal.WindowsIdentity]::GetCurrent())
$isAdmin = $currentPrincipal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)

if (-not $isAdmin) {
    Write-Warning "This script requires administrator privileges. Relaunching with elevation..."

    # Build the argument list for the elevated process
    $arguments = "-ExecutionPolicy Bypass -File `"$($MyInvocation.MyCommand.Path)`" -Action $Action"
    if ($Silent) {
        $arguments += " -Silent"
    }

    try {
        # Relaunch the script with elevation
        Start-Process powershell.exe -Verb RunAs -ArgumentList $arguments -Wait
        exit $LASTEXITCODE
    } catch {
        Write-Error "Failed to elevate privileges: $($_.Exception.Message)"
        exit 1
    }
}

# Get the script directory and root directory
$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RootDir = Split-Path -Parent $ScriptDir

# Set up transcript logging
$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
$logDir = Join-Path $env:TEMP "Caracal\logs\$Action"
$LogPath = Join-Path $logDir "${timestamp}.log"

# Ensure the log directory exists
if (-not (Test-Path $logDir)) {
    New-Item -ItemType Directory -Path $logDir -Force | Out-Null
}

# Store LogPath in script scope for logging functions
$script:LogPath = $LogPath

# Removes the client certificate the standalone Caracal app used to keep so it
# could pair with the local host. The app is part of the host now and needs no
# credential. Order matters: keyname.txt is the only record of which key
# container in the Windows store is ours, so the container goes first. Deleting
# the name file first would orphan a key nobody can identify again.
function Remove-LegacyAppIdentity {
    Write-LogMessage -Message "Removing the old app credential" -Level "Step"

    $stateDir = Join-Path $env:LOCALAPPDATA "Caracal"
    if (-not (Test-Path $stateDir)) {
        Write-LogMessage -Message "  Nothing to remove" -Level "Information"
        return
    }

    $keyNameFile = Join-Path $stateDir "keyname.txt"
    if (Test-Path $keyNameFile) {
        try {
            $keyName = (Get-Content -Path $keyNameFile -Raw).Trim()
            if ($keyName) {
                $key = [System.Security.Cryptography.CngKey]::Open($keyName)
                $key.Delete()
                Write-LogMessage -Message "  Deleted the stored private key" -Level "Information"
            }
        } catch {
            # Already gone, or not ours to open. The name file goes either way,
            # because it names nothing useful now.
            Write-LogMessage -Message "  No stored private key to delete" -Level "Information"
        }
    }

    $removed = 0
    foreach ($name in @("client.pfx", "keyname.txt", "uniqueid.txt", "servercert.pem")) {
        $path = Join-Path $stateDir $name
        if (Test-Path $path) {
            try {
                Remove-Item -Path $path -Force -ErrorAction Stop
                $removed++
            } catch {
                Write-LogMessage -Message "  Could not remove $name : $($_.Exception.Message)" -Level "Warning"
            }
        }
    }

    if ($removed -gt 0) {
        Write-LogMessage -Message "  Removed $removed file(s) the old app used to pair with this host" -Level "Information"
    } else {
        Write-LogMessage -Message "  Nothing to remove" -Level "Information"
    }
}

# Function to execute a batch script if it exists
function Invoke-ScriptIfExist {
    param(
        [string]$ScriptPath,
        [string]$Arguments = "",
        [string]$Description = "",
        [string]$Emoji = "🔧"
    )

    if ($Description) {
        Write-LogMessage -Message "$Emoji $Description" -Level "Step"
    }

    if (Test-Path $ScriptPath) {
        Write-LogMessage -Message "Executing: $ScriptPath $Arguments" -Level "Information"

        # Capture output to suppress it from console but log it
        $stdoutFile = [System.IO.Path]::GetTempFileName()
        $stderrFile = [System.IO.Path]::GetTempFileName()

        try {
            if ($Arguments -ne "") {
                $process = Start-Process `
                    -FilePath $ScriptPath `
                    -ArgumentList $Arguments `
                    -Wait `
                    -PassThru `
                    -NoNewWindow `
                    -RedirectStandardOutput $stdoutFile `
                    -RedirectStandardError $stderrFile
            } else {
                $process = Start-Process `
                    -FilePath $ScriptPath `
                    -Wait `
                    -PassThru `
                    -NoNewWindow `
                    -RedirectStandardOutput $stdoutFile `
                    -RedirectStandardError $stderrFile
            }

            # Log and display the output
            if (Test-Path $stdoutFile) {
                $output = Get-Content $stdoutFile -Raw -ErrorAction SilentlyContinue
                if ($output) {
                    # Display output with indentation
                    $output -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Information" -Color "DarkGray"
                        }
                    }
                }
            }
            if (Test-Path $stderrFile) {
                $errors = Get-Content $stderrFile -Raw -ErrorAction SilentlyContinue
                if ($errors) {
                    # Display errors with indentation
                    $errors -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Warning"
                        }
                    }
                }
            }

            if ($process.ExitCode -ne 0) {
                Write-LogMessage -Message "  ⚠ Script exited with code $($process.ExitCode): $ScriptPath" -Level "Warning"
                return $process.ExitCode
            } else {
                Write-LogMessage -Message "  ✓ Done" -Level "Success"
                return 0
            }
        } finally {
            # Clean up temp files
            if (Test-Path $stdoutFile) {
                Remove-Item $stdoutFile -Force -ErrorAction SilentlyContinue
            }
            if (Test-Path $stderrFile) {
                Remove-Item $stderrFile -Force -ErrorAction SilentlyContinue
            }
        }
    } else {
        Write-LogMessage -Message "  ⓘ Skipped (script not found)" -Level "Information" -Color "DarkGray"
        return 0
    }
}

# Function to execute Caracal.exe with arguments if it exists
function Invoke-CaracalIfExist {
    param(
        [string]$Arguments,
        [string]$Description = "",
        [string]$Emoji = "🔧"
    )

    if ($Description) {
        Write-LogMessage -Message "$Emoji $Description" -Level "Step"
    }

    $CaracalPath = Join-Path $RootDir "Caracal.exe"

    if (Test-Path $CaracalPath) {
        Write-LogMessage -Message "Executing: $CaracalPath $Arguments" -Level "Information"

        # Capture output to suppress it from console but log it
        $stdoutFile = [System.IO.Path]::GetTempFileName()
        $stderrFile = [System.IO.Path]::GetTempFileName()

        try {
            $process = Start-Process `
                -FilePath $CaracalPath `
                -ArgumentList $Arguments `
                -Wait `
                -PassThru `
                -NoNewWindow `
                -RedirectStandardOutput $stdoutFile `
                -RedirectStandardError $stderrFile

            # Log and display the output
            if (Test-Path $stdoutFile) {
                $output = Get-Content $stdoutFile -Raw -ErrorAction SilentlyContinue
                if ($output) {
                    # Display output with indentation
                    $output -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Information" -Color "DarkGray"
                        }
                    }
                }
            }
            if (Test-Path $stderrFile) {
                $errors = Get-Content $stderrFile -Raw -ErrorAction SilentlyContinue
                if ($errors) {
                    # Display errors with indentation
                    $errors -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Warning"
                        }
                    }
                }
            }

            if ($process.ExitCode -ne 0) {
                Write-LogMessage -Message "  ⚠ Caracal exited with code $($process.ExitCode)" -Level "Warning"
                return $process.ExitCode
            } else {
                Write-LogMessage -Message "  ✓ Done" -Level "Success"
                return 0
            }
        } finally {
            # Clean up temp files
            if (Test-Path $stdoutFile) {
                Remove-Item $stdoutFile -Force -ErrorAction SilentlyContinue
            }
            if (Test-Path $stderrFile) {
                Remove-Item $stderrFile -Force -ErrorAction SilentlyContinue
            }
        }
    } else {
        Write-LogMessage -Message "  ⓘ Skipped (executable not found)" -Level "Information" -Color "DarkGray"
        return 0
    }
}

# Main script logic
Write-Information ""

if ($Action -eq "install") {
    Write-FramedText `
        -Message "🔅 Caracal Installation Script" `
        -Level "Information" `
        -Color "Yellow"
    Write-Information ""

    # Refuse to configure alongside another host from the same lineage.
    #
    # Caracal is a Sunshine fork and ships the display driver unmodified, so it
    # shares Sunshine's driver identity and its default ports. Two of them on
    # one machine fight over both. Detect and stop rather than start a host that
    # will half-work, and rather than uninstall somebody else's software behind
    # their back.
    # The MSI blocks this earlier, in a launch condition, because a deferred custom
    # action cannot stop an install that has already copied files. This check is what
    # guards the paths that have no launch condition: the NSIS package and anyone
    # running this script by hand.
    #
    # The service is the whole signal, which is what the MSI launch condition
    # already keys on. It is registered by every install that can take the ports
    # and the driver, it is found wherever the user put the files, and it is
    # absent on a machine that has only ever had Caracal.
    #
    # Directories under Program Files used to be checked as a fallback and are
    # not any more. Sunshine's uninstaller leaves its config behind on purpose,
    # so C:\Program Files\Sunshine survives with nothing in it but a config
    # folder, and Test-Path cannot tell that from an install. Every machine that
    # had ever tried Sunshine and removed it was refused here.
    $rival = $null
    if (Get-Service -Name 'SunshineService' -ErrorAction SilentlyContinue) {
        $rival = 'the SunshineService service'
    }
    if ($rival) {
        Write-FramedText -Message "Another Sunshine-based host is already installed" -Level "Warning" -Color "Yellow"
        Write-LogMessage -Message "Found $rival." -Level "Warning"
        Write-LogMessage -Message "Caracal is a Sunshine fork. It uses the same display driver and the same ports, so the two cannot run on one machine." -Level "Information"
        # Deliberately not "nothing has been changed". This runs after the package
        # manager has copied files, so the claim would be false; what has not happened
        # is the part that takes the ports and the driver. Say only that.
        Write-LogMessage -Message "Setup stopped before configuring anything: no service was registered, no driver installed, and no ports taken." -Level "Information"
        Write-LogMessage -Message "Uninstall the other host, then run this installer again." -Level "Information"
        exit 2
    }

    $totalSteps = 9
    $currentStep = 0

    # Reset permissions on the install directory
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Resetting permissions on installation directory" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Write-LogMessage -Message "🔐 Resetting permissions on installation directory" -Level "Step"
    try {
        Write-LogMessage -Message "Executing: icacls.exe `"$RootDir`" /reset" -Level "Information"

        # Capture output to suppress it from console but log it
        $stdoutFile = [System.IO.Path]::GetTempFileName()
        $stderrFile = [System.IO.Path]::GetTempFileName()

        try {
            $icaclsProcess = Start-Process `
                -FilePath "icacls.exe" `
                -ArgumentList "`"$RootDir`" /reset" `
                -Wait `
                -PassThru `
                -NoNewWindow `
                -RedirectStandardOutput $stdoutFile `
                -RedirectStandardError $stderrFile

            # Log and display the output
            if (Test-Path $stdoutFile) {
                $output = Get-Content $stdoutFile -Raw -ErrorAction SilentlyContinue
                if ($output) {
                    # Display output with indentation
                    $output -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Information" -Color "DarkGray"
                        }
                    }
                }
            }
            if (Test-Path $stderrFile) {
                $errors = Get-Content $stderrFile -Raw -ErrorAction SilentlyContinue
                if ($errors) {
                    # Display errors with indentation
                    $errors -split "`r?`n" | ForEach-Object {
                        if ($_.Trim()) {
                            Write-LogMessage -Message "  $_" -Level "Warning"
                        }
                    }
                }
            }

            if ($icaclsProcess.ExitCode -eq 0) {
                Write-LogMessage -Message "  ✓ Done" -Level "Success"
            } else {
                Write-LogMessage -Message "  ⚠ Exit code $($icaclsProcess.ExitCode)" -Level "Warning"
            }
        } finally {
            # Clean up temp files
            if (Test-Path $stdoutFile) {
                Remove-Item $stdoutFile -Force -ErrorAction SilentlyContinue
            }
            if (Test-Path $stderrFile) {
                Remove-Item $stderrFile -Force -ErrorAction SilentlyContinue
            }
        }
    } catch {
        Write-LogMessage -Message "  ⚠ Failed to reset permissions: $($_.Exception.Message)" -Level "Warning"
    }
    Write-Information ""

    # 1. Update PATH (add)
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Updating system PATH" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $updatePathScript = Join-Path $RootDir "scripts\update-path.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $updatePathScript `
        -Arguments "add" `
        -Description "Adding Caracal directories to PATH" `
        -Emoji "📁"
    Write-Information ""

    # 2. Migrate configuration
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Migrating configuration" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $migrateConfigScript = Join-Path $RootDir "scripts\migrate-config.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $migrateConfigScript `
        -Description "Migrating configuration files" `
        -Emoji "⚙️"
    Write-Information ""

    # 3. Add firewall rules
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Configuring firewall" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $addFirewallScript = Join-Path $RootDir "scripts\add-firewall-rule.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $addFirewallScript `
        -Description "Adding firewall rules" `
        -Emoji "🛡️"
    Write-Information ""

    # 4. Install service
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Installing service" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $installServiceScript = Join-Path $RootDir "scripts\install-service.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $installServiceScript `
        -Description "Installing Windows Service" `
        -Emoji "⚡"
    Write-Information ""

    # 5. Configure autostart
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Configuring autostart" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $autostartScript = Join-Path $RootDir "scripts\autostart-service.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $autostartScript `
        -Description "Configuring autostart" `
        -Emoji "🚀"
    Write-Information ""

    # 6. Remove the credential the old Caracal app kept for itself.
    #
    # Before the app moved into the host process it configured the host by
    # pairing with it as if it were a remote Moonlight client, so it generated
    # an RSA key, wrote it unprotected to %LOCALAPPDATA%\Caracal\client.pfx and
    # persisted a copy in the Windows key store. Nothing presents that key any
    # more, and it would still open a full streaming session if anything did.
    #
    # This runs here rather than in the app because the installed host runs as
    # LocalSystem, where %LOCALAPPDATA% is the service account's profile. The
    # setup script runs as the person installing, so it can see the real one.
    # The pairing rows those certificates created are cleared separately, by the
    # host itself at startup.
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Removing the old app credential" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Remove-LegacyAppIdentity
    Write-Information ""

    # 7. Virtual display driver.
    #
    # Shipped exactly as libvirtualdisplay publishes it, so Caracal and Sunshine
    # share one driver identity rather than installing two that collide.
    #
    # Its catalog is signed by CN=Sunshine Virtual Display Release Signing,
    # which is self-signed: subject equals issuer and the chain is one element
    # long. Windows will not install the package unless that certificate is
    # trusted, so it is imported here, into Root because a self-signed chain has
    # nowhere else to terminate, and into TrustedPublisher so the driver
    # installs without prompting. The uninstall action takes both back out.
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Installing the virtual display driver" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Write-LogMessage -Message "🖥️ Installing the virtual display driver" -Level "Step"
    try {
        $driverDir = Join-Path $RootDir "third-party\display-driver"
        $inf = Join-Path $driverDir "SunshineVirtualDisplayDriver.inf"
        $cer = Join-Path $driverDir "SunshineVirtualDisplayDriver.cer"

        if (-not (Test-Path $inf)) {
            Write-LogMessage -Message "No driver package found at $driverDir; skipping." -Level "Warning"
        } else {
            foreach ($store in @('Root', 'TrustedPublisher')) {
                Import-Certificate -FilePath $cer -CertStoreLocation "Cert:\LocalMachine\$store" -ErrorAction Stop | Out-Null
                Write-LogMessage -Message "Trusted the driver certificate in LocalMachine\$store" -Level "Information"
            }

            # The first pnputil pass stages the package. Code 259 means no
            # device matched. Run it again after node creation to bind the
            # driver, as in libvirtualdisplay's install.ps1.
            $nefconc = Join-Path $driverDir "nefconc.exe"
            $classGuid = '{4d36e968-e325-11ce-bfc1-08002be10318}'
            $hardwareId = 'Root\SunshineVirtualDisplay'

            $stage = { param($label)
                $out = & pnputil.exe /add-driver $inf /install 2>&1
                Write-LogMessage -Message ("$label`n" + ($out -join "`n")) -Level "Information"
                if ($LASTEXITCODE -notin @(0, 259, 3010)) {
                    Write-LogMessage -Message "pnputil returned $LASTEXITCODE" -Level "Warning"
                }
            }

            & $stage "Staging the driver package"

            if (Test-Path $nefconc) {
                $out = & $nefconc --create-device-node --class-name Display --class-guid $classGuid --hardware-id $hardwareId 2>&1
                Write-LogMessage -Message ($out -join "`n") -Level "Information"
                if ($LASTEXITCODE -ne 0) {
                    Write-LogMessage -Message "nefconc returned $LASTEXITCODE creating the device node" -Level "Warning"
                }

                & $stage "Binding the driver to the new device node"

                $out = & pnputil.exe /scan-devices 2>&1
                Write-LogMessage -Message ($out -join "`n") -Level "Information"

                # Say what actually happened rather than assuming it worked. A
                # node whose driver did not bind reports Stopped here.
                $dev = Get-PnpDevice -EA SilentlyContinue | Where-Object { $_.InstanceId -eq 'ROOT\DISPLAY\0000' }
                if ($dev -and $dev.Status -eq 'OK' -and $dev.FriendlyName) {
                    Write-LogMessage -Message "Virtual display ready: $($dev.FriendlyName)" -Level "Success"
                } else {
                    Write-LogMessage -Message "Virtual display device created but the driver did not report ready; a reboot may be needed." -Level "Warning"
                }
            } else {
                Write-LogMessage -Message "nefconc.exe is missing; the driver is staged but no display device was created." -Level "Warning"
            }

            # The Vulkan HDR layer ships inside the driver package and is
            # registered by path, so it points at the installed copy.
            $layerJson = Join-Path $driverDir "vulkan-layer\VkLayer_sunshine_hdr.json"
            if (Test-Path $layerJson) {
                $layerKey = "HKLM:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"
                New-Item -Path $layerKey -Force -ErrorAction SilentlyContinue | Out-Null
                New-ItemProperty -Path $layerKey -Name $layerJson -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
                Write-LogMessage -Message "Registered the Vulkan HDR layer" -Level "Information"
            }
        }
    } catch {
        Write-LogMessage -Message "Could not install the virtual display driver: $_" -Level "Warning"
        Write-LogMessage -Message "Caracal will still stream your real monitor; headless and client-resolution modes need this driver." -Level "Information"
    }
    Write-Information ""

    # 8. Start the settings window at logon, in the session the person is in.
    #
    # The service runs the host in the console session, because that is the
    # only desktop capture can read. Windows session isolation means a window
    # created there is invisible to anyone connected over RDP, so the host
    # cannot simply open one. Letting Windows start the UI at logon puts it in
    # the right session as the right user with no token juggling at all, which
    # is both simpler and more reliable than a service reaching across
    # sessions. The UI attaches to the host over a named pipe once it is up.
    $currentStep++
    Write-Progress `
        -Activity "Installing Caracal" `
        -Status "Registering the settings window to start at logon" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Write-LogMessage -Message "🪟 Registering the settings window to start at logon" -Level "Step"
    try {
        $runKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run"
        $uiCommand = "`"$(Join-Path $RootDir 'Caracal.exe')`" --ui"
        New-Item -Path $runKey -Force -ErrorAction SilentlyContinue | Out-Null
        Set-ItemProperty -Path $runKey -Name "Caracal" -Value $uiCommand -ErrorAction Stop
        Write-LogMessage -Message "Registered: $uiCommand" -Level "Information"

        # The person installing is already logged in, so their logon has been
        # and gone. Start it now rather than making them sign out to see it.
        Start-Process -FilePath (Join-Path $RootDir 'Caracal.exe') -ArgumentList "--ui" -ErrorAction SilentlyContinue
    } catch {
        Write-LogMessage -Message "Could not register the settings window: $_" -Level "Warning"
    }
    Write-Information ""

    Write-Progress -Activity "Installing Caracal" -Completed
    Write-FramedText -Message "✓ Caracal installation completed successfully!" -Level "Success"

    # No documentation link is opened here. The installer used to launch
    # LizardByte's Sunshine docs at the end of every install, which is a
    # different product.

} elseif ($Action -eq "uninstall") {
    Write-FramedText `
        -Message "🗑️  Caracal Uninstallation Script" `
        -Level "Information" `
        -Color "Yellow"
    Write-Information ""

    $totalSteps = 6
    $currentStep = 0

    # 1. Delete firewall rules
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Removing firewall rules" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $deleteFirewallScript = Join-Path $RootDir "scripts\delete-firewall-rule.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $deleteFirewallScript `
        -Description "Removing firewall rules" `
        -Emoji "🛡️"
    Write-Information ""

    # 2. Uninstall service
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Uninstalling service" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $uninstallServiceScript = Join-Path $RootDir "scripts\uninstall-service.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $uninstallServiceScript `
        -Description "Removing Windows Service" `
        -Emoji "⚡"
    Write-Information ""

    # 3. Restore NVIDIA preferences
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Restoring NVIDIA settings" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Invoke-CaracalIfExist `
        -Arguments "--restore-nvprefs-undo" `
        -Description "Restoring NVIDIA preferences" `
        -Emoji "🎮"
    Write-Information ""

    # 4. Update PATH (remove)
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Cleaning up system PATH" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    $updatePathScript = Join-Path $RootDir "scripts\update-path.bat"
    Invoke-ScriptIfExist `
        -ScriptPath $updatePathScript `
        -Arguments "remove" `
        -Description "Removing from PATH" `
        -Emoji "📁"
    Write-Information ""

    # 5. Virtual display driver, and the trust it needed.
    #
    # The certificate removal is the half upstream's uninstaller skips, which is
    # how a machine that once tried Sunshine ends up trusting a ten-year
    # self-signed root long after the software is gone. Taking it out is the
    # whole reason this step exists.
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Removing the virtual display driver" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Write-LogMessage -Message "🖥️ Removing the virtual display driver" -Level "Step"
    try {
        # Device node first, then the package. Deleting a driver still bound to
        # a live device leaves the node behind as an unknown device.
        $nefconc = Join-Path $RootDir "third-party\display-driver\nefconc.exe"
        if (Test-Path $nefconc) {
            & $nefconc --remove-device-node --hardware-id 'Root\SunshineVirtualDisplay' `
                --class-guid '{4d36e968-e325-11ce-bfc1-08002be10318}' 2>&1 |
                ForEach-Object { Write-LogMessage -Message $_ -Level "Information" }
        }

        # Match on the INF's original name: pnputil renames published copies to
        # oemNN.inf, so the installed name is not the one that was shipped.
        $published = & pnputil.exe /enum-drivers 2>&1
        $current = $null
        foreach ($line in $published) {
            if ($line -match 'Published Name\s*:\s*(oem\d+\.inf)') { $current = $Matches[1] }
            if ($line -match 'Original Name\s*:\s*SunshineVirtualDisplayDriver\.inf' -and $current) {
                Write-LogMessage -Message "Removing driver package $current" -Level "Information"
                & pnputil.exe /delete-driver $current /uninstall /force 2>&1 |
                    ForEach-Object { Write-LogMessage -Message $_ -Level "Information" }
            }
        }

        $layerKey = "HKLM:\SOFTWARE\Khronos\Vulkan\ImplicitLayers"
        if (Test-Path $layerKey) {
            Get-Item $layerKey | Select-Object -ExpandProperty Property |
                Where-Object { $_ -like "*VkLayer_sunshine_hdr.json" } |
                ForEach-Object { Remove-ItemProperty -Path $layerKey -Name $_ -ErrorAction SilentlyContinue }
        }

        foreach ($store in @('Root', 'TrustedPublisher')) {
            Get-ChildItem "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
                Where-Object { $_.Subject -eq 'CN=Sunshine Virtual Display Release Signing' } |
                ForEach-Object {
                    Remove-Item $_.PSPath -Force -ErrorAction SilentlyContinue
                    Write-LogMessage -Message "Removed the driver certificate from LocalMachine\$store" -Level "Information"
                }
        }
    } catch {
        Write-LogMessage -Message "Could not fully remove the virtual display driver: $_" -Level "Warning"
    }
    Write-Information ""

    # 6. Stop the settings window starting at logon, and close the one running.
    $currentStep++
    Write-Progress `
        -Activity "Uninstalling Caracal" `
        -Status "Removing the logon entry for the settings window" `
        -PercentComplete (($currentStep / $totalSteps) * 100)
    Write-LogMessage -Message "🪟 Removing the logon entry for the settings window" -Level "Step"
    try {
        Remove-ItemProperty `
            -Path "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run" `
            -Name "Caracal" `
            -ErrorAction SilentlyContinue
        Get-Process -Name "Caracal" -ErrorAction SilentlyContinue |
            Stop-Process -Force -ErrorAction SilentlyContinue
    } catch {
        Write-LogMessage -Message "Could not remove the logon entry: $_" -Level "Warning"
    }
    Write-Information ""

    Write-Progress -Activity "Uninstalling Caracal" -Completed
    Write-FramedText `
        -Message "✓ Caracal uninstallation completed successfully!" `
        -Level "Success"
}

Write-Information ""
exit 0
