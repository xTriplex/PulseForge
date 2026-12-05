param(
	[Parameter(Mandatory = $true)][string]$ProxyPath,
	[Parameter(Mandatory = $true)][string]$EditorPath,
	[Parameter(Mandatory = $true)][string]$SourceProject,
	[Parameter(Mandatory = $true)][string]$TestRoot
)

$ErrorActionPreference = 'Stop'

function Assert-That([bool]$Condition, [string]$Message) {
	if (-not $Condition) { throw $Message }
}

function New-McpSession([string]$ProjectPath, [string]$WorkingDirectory, [string]$UserData, [string]$Settings) {
	$start = [System.Diagnostics.ProcessStartInfo]::new()
	$start.FileName = $ProxyPath
	$start.Arguments = '--project "' + $ProjectPath + '" --editor "' + $EditorPath + '"'
	$start.WorkingDirectory = $WorkingDirectory
	$start.UseShellExecute = $false
	$start.CreateNoWindow = $true
	$start.RedirectStandardInput = $true
	$start.RedirectStandardOutput = $true
	$start.EnvironmentVariables['PULSEFORGE_USER_DATA_DIR'] = $UserData
	$start.EnvironmentVariables['PULSEFORGE_EDITOR_SETTINGS_DIR'] = $Settings
	$process = [System.Diagnostics.Process]::new()
	$process.StartInfo = $start
	if (-not $process.Start()) { throw 'Could not start the private MCP proxy.' }
	return [pscustomobject]@{
		Process = $process
		NextID = 1
	}
}

function Invoke-McpRequest($Session, [string]$Method, [hashtable]$Parameters) {
	$id = $Session.NextID
	$Session.NextID++
	$meta = @{
		'io.modelcontextprotocol/protocolVersion' = '2026-07-28'
		'io.modelcontextprotocol/clientCapabilities' = @{}
		'io.modelcontextprotocol/clientInfo' = @{ name = 'PulseForge private workflow regression'; version = '1' }
	}
	$params = @{}
	foreach ($key in $Parameters.Keys) { $params[$key] = $Parameters[$key] }
	$params['_meta'] = $meta
	$request = @{ jsonrpc = '2.0'; id = $id; method = $Method; params = $params } | ConvertTo-Json -Compress -Depth 32
	$Session.Process.StandardInput.WriteLine($request)
	$Session.Process.StandardInput.Flush()
	$read = $Session.Process.StandardOutput.ReadLineAsync()
	if (-not $read.Wait(90000)) {
		throw "Timed out waiting for MCP $Method. Check the CTest stderr output."
	}
	$line = $read.Result
	if ([string]::IsNullOrEmpty($line)) {
		throw "The private Editor closed its MCP output during $Method. Check the CTest stderr output."
	}
	$response = $line | ConvertFrom-Json
	Assert-That ($response.id -eq $id) "MCP response id mismatch for $Method."
	Assert-That (-not $response.error) "MCP JSON-RPC error for ${Method}: $($response.error | ConvertTo-Json -Compress)"
	return $response.result
}

function Invoke-McpTool($Session, [string]$Name, [hashtable]$Arguments) {
	$result = Invoke-McpRequest $Session 'tools/call' @{ name = $Name; arguments = $Arguments }
	if ($result.isError) {
		if ($result.structuredContent) { throw "$Name failed: $($result.structuredContent | ConvertTo-Json -Compress -Depth 12)" }
		throw "$Name failed: $($result | ConvertTo-Json -Compress -Depth 12)"
	}
	return $result.structuredContent
}

function Start-McpSession($Session) {
	$discovery = Invoke-McpRequest $Session 'server/discover' @{}
	Assert-That ($discovery.resultType -eq 'complete') 'MCP discovery did not complete.'
	$tools = Invoke-McpRequest $Session 'tools/list' @{}
	$names = @($tools.tools | ForEach-Object { $_.name })
	foreach ($name in @('project.create','scene.inspect','entity.property.set','scene.save','play.start','play.stop')) {
		Assert-That ($names -contains $name) "The Editor MCP tool list is missing $name."
	}
}

function Stop-McpSession($Session) {
	if ($Session.Process -and -not $Session.Process.HasExited) {
		$Session.Process.StandardInput.Close()
		if (-not $Session.Process.WaitForExit(45000)) {
			$Session.Process.Kill()
			$Session.Process.WaitForExit(10000) | Out-Null
			throw 'Private Editor did not stop after MCP client EOF.'
		}
	}
	if ($Session.Process) {
		$Session.Process.WaitForExit()
		$exitCode = $Session.Process.ExitCode
		if ($exitCode -ne 0) { throw "Private Editor exited with code $exitCode." }
		$Session.Process.Dispose()
	}
}

$ProxyPath = (Resolve-Path -LiteralPath $ProxyPath).Path
$EditorPath = (Resolve-Path -LiteralPath $EditorPath).Path
$SourceProject = (Resolve-Path -LiteralPath $SourceProject).Path
$TestRoot = [System.IO.Path]::GetFullPath($TestRoot)
Assert-That (Test-Path -LiteralPath $ProxyPath -PathType Leaf) 'Proxy executable is unavailable.'
Assert-That (Test-Path -LiteralPath $EditorPath -PathType Leaf) 'Editor executable is unavailable.'
Assert-That (Test-Path -LiteralPath $SourceProject -PathType Leaf) 'Source fixture project is unavailable.'

# This is an actual Editor integration test. Do not turn a missing platform Vulkan runtime into an MCP failure:
# report an explicit CTest skip before starting a process that cannot initialize its required renderer.
if ($env:OS -eq 'Windows_NT') {
	if (-not ('PulseForgeVulkanRuntimeProbe' -as [type])) {
		Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class PulseForgeVulkanRuntimeProbe
{
    [DllImport("kernel32.dll", EntryPoint = "LoadLibraryW", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern IntPtr LoadLibrary(string path);
    [DllImport("kernel32.dll", EntryPoint = "FreeLibrary", SetLastError = true)]
    public static extern bool FreeLibrary(IntPtr module);
}
'@
	}
	$vulkanLoader = [PulseForgeVulkanRuntimeProbe]::LoadLibrary('vulkan-1.dll')
	if ($vulkanLoader -eq [IntPtr]::Zero) {
		$loaderError = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
		[Console]::WriteLine("PULSEFORGE_EDITOR_MCP_WORKFLOW=SKIPPED; Vulkan runtime loader unavailable (Win32 error $loaderError).")
		exit 77
	}
	[void][PulseForgeVulkanRuntimeProbe]::FreeLibrary($vulkanLoader)
}

New-Item -ItemType Directory -Force -Path $TestRoot | Out-Null
$runRoot = Join-Path $TestRoot ('run-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $runRoot | Out-Null

try {
	$initialRoot = Join-Path $runRoot 'Selected Project'
	New-Item -ItemType Directory -Path $initialRoot | Out-Null
	Get-ChildItem -LiteralPath (Split-Path -Parent $SourceProject) -Force | Where-Object {
		$_.Name -ne '.pulseforge' -and $_.Name -ne '__pycache__'
	} | ForEach-Object {
		Copy-Item -LiteralPath $_.FullName -Destination $initialRoot -Recurse -Force
	}
	$initialProject = Join-Path $initialRoot (Split-Path -Leaf $SourceProject)
	$userData = Join-Path $runRoot 'User Data'
	$settings = Join-Path $runRoot 'Editor Settings'
	New-Item -ItemType Directory -Path $userData,$settings | Out-Null

	$first = New-McpSession $initialProject $initialRoot $userData $settings
	try {
		Start-McpSession $first
		$selected = Invoke-McpTool $first 'project.inspect' @{}
		$create = Invoke-McpTool $first 'project.create' @{
			projectId = $selected.projectId
			projectFile = 'Agent Workflow/Agent Workflow.pfproj'
			template = 'starter3D'
		}
		Assert-That ($create.created -eq $true) 'Editor did not create a Starter3D project through MCP.'
		$project = Invoke-McpTool $first 'project.inspect' @{}
		Assert-That ($project.projectFile -eq 'Agent Workflow.pfproj') 'Editor did not activate the new project.'

		$before = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		$cube = $before.entities | Where-Object { $_.name -eq 'Starter Cube' } | Select-Object -First 1
		Assert-That ($null -ne $cube) 'Starter3D scene is missing the expected cube.'
		$identity = @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			entityId = $cube.entityId
			expectedRevision = $before.revision
		}
		$properties = Invoke-McpTool $first 'entity.properties.inspect' $identity
		$translationProperty = $properties.properties | Where-Object {
			$_.componentId -eq 'transform' -and $_.propertyId -eq 'translation' -and $_.editable
		} | Select-Object -First 1
		Assert-That ($null -ne $translationProperty) 'Property discovery did not expose Starter Cube translation.'

		$edit = @{}
		foreach ($key in $identity.Keys) { $edit[$key] = $identity[$key] }
		$edit.componentId = 'transform'
		$edit.propertyId = 'translation'
		$edit.value = [double[]]@(2.25, 0.5, -1.75)
		$changed = Invoke-McpTool $first 'entity.property.set' $edit
		Assert-That ($changed.dirty -eq $true -and $changed.canUndo -eq $true) 'Property edit did not enter scene history.'

		$stale = Invoke-McpRequest $first 'tools/call' @{ name = 'entity.property.set'; arguments = $edit }
		Assert-That ($stale.isError -eq $true) 'Stale scene revision was accepted.'
		$afterStale = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		Assert-That ($afterStale.revision -eq $changed.revision -and $afterStale.dirty -eq $true) 'Stale edit changed revision or dirty state.'
		$changedCube = $afterStale.entities | Where-Object { $_.entityId -eq $cube.entityId } | Select-Object -First 1
		Assert-That (($changedCube.transform.translation -join ',') -eq '2.25,0.5,-1.75') 'Rejected stale edit changed the property.'

		$saved = Invoke-McpTool $first 'scene.save' @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			expectedRevision = $changed.revision
		}
		Assert-That ($saved.dirty -eq $false) 'Scene save did not establish a clean savepoint.'
		$started = Invoke-McpTool $first 'play.start' @{}
		Assert-That ($started.running -eq $true) 'Editor Play did not start from MCP.'
		$playState = Invoke-McpTool $first 'play.inspect' @{}
		Assert-That ($playState.running -eq $true) 'Play inspection did not observe the active session.'
		$stopped = Invoke-McpTool $first 'play.stop' @{}
		Assert-That ($stopped.running -eq $false) 'Editor Play did not stop from MCP.'
	}
	finally { Stop-McpSession $first }

	$createdProjectFile = Join-Path $initialRoot 'Agent Workflow\Agent Workflow.pfproj'
	$reopened = New-McpSession $createdProjectFile $initialRoot $userData $settings
	try {
		Start-McpSession $reopened
		$projectAfterOpen = Invoke-McpTool $reopened 'project.inspect' @{}
		$sceneAfterOpen = Invoke-McpTool $reopened 'scene.inspect' @{ limit = 32 }
		$cubeAfterOpen = $sceneAfterOpen.entities | Where-Object { $_.name -eq 'Starter Cube' } | Select-Object -First 1
		Assert-That ($null -ne $cubeAfterOpen -and $cubeAfterOpen.entityId -eq $identity.entityId) 'Entity identity changed after reopening.'
		Assert-That (($cubeAfterOpen.transform.translation -join ',') -eq '2.25,0.5,-1.75' -and $sceneAfterOpen.dirty -eq $false) 'Saved edit did not survive a fresh Editor process.'
		Assert-That ($projectAfterOpen.projectId -eq $project.projectId) 'Project identity changed after reopening.'
	}
	finally { Stop-McpSession $reopened }

	Write-Output 'Private Editor MCP workflow passed: discovery, project creation, property discovery/edit, stale revision rejection, save, Play/Stop, and fresh-process reopen.'
}
finally {
	if (Test-Path -LiteralPath $runRoot) {
		try { Remove-Item -LiteralPath $runRoot -Recurse -Force }
		catch { Write-Warning "Could not remove owned private workflow fixture '$runRoot': $($_.Exception.Message)" }
	}
}
