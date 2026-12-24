<#
.SYNOPSIS
Sets up a throwaway project for trying Sync and Restart Editor by hand, and opens it.

.DESCRIPTION
The automated tests replace the restart question, the save prompt and the restart itself with stand-ins. This
script prepares the real thing under Saved/SyncTrial: a project with a map that uses the Blueprint BP_Trial, a bare
repository as its server, and a teammate's newer BP_Trial on that server, ready to be synced.

It then serves LFS locks for the project on this computer until you press Ctrl+C. Running it again starts over.

It commits and pushes, to repositories under Saved/SyncTrial only. Like the commit tests, a person runs it.
Build GitUnrealDevEditor first: the project uses this repository's plugin.

.PARAMETER ServeOnly
Keep the project as it is and only serve locks (which starts with none held).

.PARAMETER AssetsOnly
Only create the assets, which later runs reuse. Makes no repositories and no commits.

.PARAMETER Port
The port for the lock server.

.PARAMETER EngineDir
The engine folder. The default is the UE 5.7 launcher install.

.EXAMPLE
powershell -ExecutionPolicy Bypass -File Tools/SyncTrial.ps1
#>
[CmdletBinding()]
param(
    [switch]$ServeOnly,
    [switch]$AssetsOnly,
    [int]$Port = 47811,
    [string]$EngineDir = "C:\Program Files\Epic Games\UE_5.7\Engine"
)

$ErrorActionPreference = "Stop"
$RepoDir = Split-Path -Parent $PSScriptRoot
$Trial = Join-Path $RepoDir "Saved\SyncTrial"
$Assets = Join-Path $Trial "Assets"
$Server = Join-Path $Trial "Server.git"
$Mine = Join-Path $Trial "Project"
$Teammate = Join-Path $Trial "Teammate"
$Utf8 = New-Object System.Text.UTF8Encoding $false # git and Unreal don't want a byte order mark

function Write-Text([string]$Path, [string]$Text) {
    New-Item -ItemType Directory -Force (Split-Path -Parent $Path) | Out-Null
    [IO.File]::WriteAllText($Path, $Text, $Utf8)
}

function Invoke-Git([string]$Folder, [string[]]$Arguments) {
    $ErrorActionPreference = "Continue" # git writes progress to stderr
    & git -C $Folder @Arguments 2>&1 | ForEach-Object { Write-Verbose "$_" }
    if ($LASTEXITCODE -ne 0) { throw "git $($Arguments -join ' ') failed in $Folder. Run again with -Verbose for details." }
}

function Write-Project([string]$Folder, [string[]]$Plugins) {
    $List = @($Plugins | ForEach-Object { @{ Name = $_; Enabled = $true } })
    $Project = @{ FileVersion = 3; EngineAssociation = "5.7"; AdditionalPluginDirectories = @((Join-Path $RepoDir "Plugins").Replace("\", "/")); Plugins = $List }
    Write-Text (Join-Path $Folder "SyncTrial.uproject") ($Project | ConvertTo-Json -Depth 5)
    Write-Text (Join-Path $Folder "Config\DefaultEngine.ini") "[/Script/EngineSettings.GameMapsSettings]`nEditorStartupMap=/Game/Main`nGameDefaultMap=/Game/Main`n"
}

# The assets: Main.umap, and two versions of BP_Trial that differ in Initial Life Span (1 and 2).
function New-TrialAssets {
    Write-Host "Creating the assets (once, about a minute)..."
    Write-Project $Assets @("PythonScriptPlugin", "EditorScriptingUtilities")
    $Script = Join-Path $Assets "MakeAssets.py"
    Write-Text $Script @'
import os, shutil, unreal
content = unreal.Paths.convert_relative_path_to_full(unreal.Paths.project_content_dir())
out = os.path.join(os.path.dirname(os.path.normpath(content)), "Out")
os.makedirs(out, exist_ok=True)
levels = unreal.get_editor_subsystem(unreal.LevelEditorSubsystem)
actors = unreal.get_editor_subsystem(unreal.EditorActorSubsystem)
factory = unreal.BlueprintFactory()
factory.set_editor_property("parent_class", unreal.Actor)
blueprint = unreal.AssetToolsHelpers.get_asset_tools().create_asset("BP_Trial", "/Game", unreal.Blueprint, factory)
def save(life_span, name):
    unreal.get_default_object(blueprint.generated_class()).set_editor_property("initial_life_span", life_span)
    assert unreal.EditorAssetLibrary.save_loaded_asset(blueprint, False)
    shutil.copyfile(os.path.join(content, "BP_Trial.uasset"), os.path.join(out, name))
unreal.BlueprintEditorLibrary.compile_blueprint(blueprint)
save(1.0, "BP_Trial_1.uasset")
assert levels.new_level_from_template("/Game/Main", "/Engine/Maps/Templates/Template_Default")
assert actors.spawn_actor_from_class(blueprint.generated_class(), unreal.Vector(0, 0, 100))
cube = actors.spawn_actor_from_object(unreal.load_asset("/Engine/BasicShapes/Cube"), unreal.Vector(0, 200, 100))
cube.set_actor_label("MoveMe")
assert levels.save_current_level()
shutil.copyfile(os.path.join(content, "Main.umap"), os.path.join(out, "Main.umap"))
save(2.0, "BP_Trial_2.uasset")
open(os.path.join(out, "Done"), "w").close()
'@
    $Editor = Join-Path $EngineDir "Binaries\Win64\UnrealEditor-Cmd.exe"
    $Arguments = "`"$(Join-Path $Assets 'SyncTrial.uproject')`" `"-ExecutePythonScript=$($Script.Replace('\', '/'))`" -unattended -RenderOffscreen -nosplash"
    $Process = Start-Process -FilePath $Editor -ArgumentList $Arguments -PassThru -WindowStyle Hidden
    if (-not $Process.WaitForExit(10 * 60 * 1000)) {
        Stop-Process -Id $Process.Id -Force
        throw "Creating the assets took longer than 10 minutes; stopped."
    }
    if (-not (Test-Path (Join-Path $Assets "Out\Done"))) {
        throw "Creating the assets failed. See $Assets\Saved\Logs\SyncTrial.log."
    }
}

function New-TrialRepositories {
    foreach ($Folder in $Mine, $Teammate, $Server) {
        if (Test-Path $Folder) {
            try { Remove-Item -LiteralPath $Folder -Recurse -Force }
            catch { throw "Couldn't delete $Folder. Close the trial's editor first. ($_)" }
        }
    }
    $Out = Join-Path $Assets "Out"
    # Pushes skip hooks: a Git LFS hook would wait for the lock server, which starts later.
    & git init -q --bare -b main $Server
    & git init -q -b main $Mine
    if (-not (Test-Path (Join-Path $Mine ".git")) -or -not (Test-Path (Join-Path $Server "HEAD"))) { throw "git init failed." }
    Write-Project $Mine @("GitUnreal")
    Write-Text (Join-Path $Mine ".gitattributes") "*.uasset lockable -text`n*.umap lockable -text`n"
    Write-Text (Join-Path $Mine ".gitignore") "Binaries/`nDerivedDataCache/`nIntermediate/`nSaved/`n"
    New-Item -ItemType Directory -Force (Join-Path $Mine "Content") | Out-Null
    Copy-Item (Join-Path $Out "BP_Trial_1.uasset") (Join-Path $Mine "Content\BP_Trial.uasset")
    Copy-Item (Join-Path $Out "Main.umap") (Join-Path $Mine "Content\Main.umap")
    Set-TrialConfig $Mine "Trial User"
    Invoke-Git $Mine @("remote", "add", "origin", $Server.Replace("\", "/"))
    Invoke-Git $Mine @("add", "-A")
    Invoke-Git $Mine @("commit", "-q", "-m", "Trial project")
    Invoke-Git $Mine @("push", "-q", "--no-verify", "-u", "origin", "main")

    Invoke-Git $Trial @("clone", "-q", "-c", "core.autocrlf=false", $Server.Replace("\", "/"), "Teammate")
    Set-TrialConfig $Teammate "Trial Teammate"
    $Newer = Join-Path $Teammate "Content\BP_Trial.uasset"
    Set-ItemProperty $Newer IsReadOnly $false
    Copy-Item (Join-Path $Out "BP_Trial_2.uasset") $Newer -Force
    Invoke-Git $Teammate @("commit", "-q", "-m", "BP_Trial: Initial Life Span 2", "--", "Content/BP_Trial.uasset")
    $Changed = @(& git -C $Teammate diff --name-only HEAD~1 HEAD) + @(& git -C $Teammate status --porcelain)
    if ("$Changed" -ne "Content/BP_Trial.uasset") { throw "The teammate's copy should only change BP_Trial, but has: $Changed" }
    Invoke-Git $Teammate @("push", "-q", "--no-verify", "origin", "main")

    # As after a normal clone: lockable files are read-only until they're checked out.
    Get-ChildItem (Join-Path $Mine "Content") -File | ForEach-Object { $_.IsReadOnly = $true }
    Write-Text (Join-Path $Mine "Saved\Config\WindowsEditor\SourceControlSettings.ini") "[SourceControl.SourceControlSettings]`nProvider=Git-Unreal`n"
}

function Set-TrialConfig([string]$Folder, [string]$Name) {
    Invoke-Git $Folder @("config", "user.name", $Name)
    Invoke-Git $Folder @("config", "user.email", "trial@example.invalid")
    Invoke-Git $Folder @("config", "commit.gpgsign", "false")
    Invoke-Git $Folder @("config", "core.autocrlf", "false")
    Invoke-Git $Folder @("config", "lfs.url", "http://localhost:$Port/info/lfs")
}

# A minimal LFS lock server: one user, who owns every lock.
function Get-LockReply([string]$Verb, [string]$Path, $Body, [hashtable]$Query, [Collections.ArrayList]$Locks) {
    if ($Verb -eq "POST" -and $Path -eq "/info/lfs/locks/verify") {
        return 200, @{ ours = @($Locks); theirs = @() }
    }
    if ($Verb -eq "GET" -and $Path -eq "/info/lfs/locks") {
        return 200, @{ locks = @($Locks | Where-Object { -not $Query.path -or $_.path -ceq $Query.path }) }
    }
    if ($Verb -eq "POST" -and $Path -eq "/info/lfs/locks") {
        $Existing = $Locks | Where-Object { $_.path -ceq $Body.path } | Select-Object -First 1
        if ($Existing) { return 409, @{ lock = $Existing; message = "already created lock" } }
        $Lock = @{ id = [guid]::NewGuid().ToString("N"); path = $Body.path; locked_at = [DateTime]::UtcNow.ToString("yyyy-MM-ddTHH:mm:ssZ"); owner = @{ name = "Trial User" } }
        [void]$Locks.Add($Lock)
        return 201, @{ lock = $Lock }
    }
    if ($Verb -eq "POST" -and $Path -match "^/info/lfs/locks/([^/]+)/unlock$") {
        $Id = $Matches[1]
        $Existing = $Locks | Where-Object { $_.id -eq $Id } | Select-Object -First 1
        if (-not $Existing) { return 404, @{ message = "lock not found" } }
        $Locks.Remove($Existing)
        return 200, @{ lock = $Existing }
    }
    return 404, @{ message = "not found" }
}

function Start-LockServer([Net.HttpListener]$Listener) {
    $Locks = New-Object Collections.ArrayList
    try {
        while ($true) {
            $Pending = $Listener.GetContextAsync()
            while (-not $Pending.Wait(200)) { } # short waits, so Ctrl+C works
            $Context = $Pending.Result
            try {
                $Request = $Context.Request
                $Text = (New-Object IO.StreamReader $Request.InputStream, $Utf8).ReadToEnd()
                $Body = if ($Text) { $Text | ConvertFrom-Json } else { $null }
                $Status, $Reply = Get-LockReply $Request.HttpMethod $Request.Url.AbsolutePath $Body @{ path = $Request.QueryString["path"] } $Locks
                $Bytes = $Utf8.GetBytes((ConvertTo-Json $Reply -Depth 6 -Compress))
                $Context.Response.StatusCode = $Status
                $Context.Response.ContentType = "application/vnd.git-lfs+json"
                $Context.Response.ContentLength64 = $Bytes.Length
                $Context.Response.OutputStream.Write($Bytes, 0, $Bytes.Length)
                $Context.Response.Close()
            }
            catch {
                Write-Host "Lock server: $_" -ForegroundColor Yellow
                $Context.Response.Abort()
            }
        }
    }
    finally {
        $Listener.Stop()
    }
}

if (-not $ServeOnly -and -not (Test-Path (Join-Path $Assets "Out\Done"))) { New-TrialAssets }
if ($AssetsOnly) { exit 0 }

$Listener = New-Object Net.HttpListener
$Listener.Prefixes.Add("http://localhost:$Port/")
try { $Listener.Start() }
catch { throw "Port $Port is in use. Is this script already running? Otherwise pass -Port. ($_)" }

if (-not $ServeOnly) {
    New-TrialRepositories
    Start-Process (Join-Path $EngineDir "Binaries\Win64\UnrealEditor.exe") "`"$(Join-Path $Mine 'SyncTrial.uproject')`""
    Write-Host @"

The trial project is opening. BP_Trial has Initial Life Span 1 (open it, Class Defaults); the server has 2.

Check 1, restart:
  1. Revision Control (bottom right) > Sync Content.
  2. Choose Sync and Restart Editor. The editor should reopen, and Initial Life Span should be 2.

Check 2, cancelled restart (close the editor, then run this script again to start over):
  1. Move the cube MoveMe, and don't save.
  2. Sync Content. In the first Save Content window, click Don't Save, then Yes to continue.
  3. Choose Sync and Restart Editor. A second Save Content window opens: click Cancel this time, not Don't Save
     (which restarts, as it should). The editor should stay open.
  4. Right-click BP_Trial > Revision Control > Check Out. Unreal says it could not be checked out;
     after you close that message, a notification at the bottom right gives the reason, "Restart the editor first".

Check 3, check in while behind (close the editor and run this script again first, and don't sync before step 3:
after a sync there is nothing left to merge, and no notification):
  1. Move the cube MoveMe, save, and check the map out when asked.
  2. Revision Control > Submit Content, and submit. After the "Checked in" message, a second notification says
     that the check-in was merged on the server, with the buttons Sync Content and Later.
  3. Click Sync Content. It should ask to sync and restart the editor, because of BP_Trial. The restarted editor
     should show the moved cube, and Initial Life Span 2.

"@
}
Write-Host "Serving locks on port $Port. Keep this window open while you use the trial project; press Ctrl+C when done."
Start-LockServer $Listener
