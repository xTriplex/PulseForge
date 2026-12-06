param(
	[Parameter(Mandatory = $true)][string]$ProxyPath,
	[Parameter(Mandatory = $true)][string]$EditorPath,
	[Parameter(Mandatory = $true)][string]$SourceProject,
	[Parameter(Mandatory = $true)][string]$GameplayInputProject,
	[Parameter(Mandatory = $true)][string]$RuntimeUIProject,
	[Parameter(Mandatory = $true)][string]$SignalRelayProject,
	[Parameter(Mandatory = $true)][string]$PythonExecutable,
	[Parameter(Mandatory = $true)][string]$PackageAcceptanceScript,
	[Parameter(Mandatory = $true)][string]$TestRoot
)

$ErrorActionPreference = 'Stop'

function Assert-That([bool]$Condition, [string]$Message) {
	if (-not $Condition) { throw $Message }
}

function Get-PackageDigest([string]$PackagePath) {
	$root = [System.IO.Path]::GetFullPath($PackagePath).TrimEnd([System.IO.Path]::DirectorySeparatorChar) +
		[System.IO.Path]::DirectorySeparatorChar
	if (-not (Test-Path -LiteralPath $root -PathType Container)) { throw "Package directory is unavailable: $root" }
	$hash = [System.Security.Cryptography.IncrementalHash]::CreateHash([System.Security.Cryptography.HashAlgorithmName]::SHA256)
	$fileCount = 0
	try {
		$entries = @(Get-ChildItem -LiteralPath $root -Force -Recurse)
		foreach ($entry in $entries) {
			if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
				throw "Refusing a reparse point in exported package: $($entry.FullName)"
			}
		}
		$files = @($entries | Where-Object { -not $_.PSIsContainer } | Sort-Object {
			$_.FullName.Substring($root.Length).Replace('\', '/')
		})
		foreach ($file in $files) {
			$relativePath = $file.FullName.Substring($root.Length).Replace('\', '/')
			$fileHash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
			$identity = [System.Text.Encoding]::UTF8.GetBytes("$relativePath`0$fileHash`n")
			$hash.AppendData($identity)
			$fileCount++
		}
		if ($fileCount -eq 0) { throw "Exported package is empty: $root" }
		return [pscustomobject]@{
			FileCount = $fileCount
			Sha256 = [BitConverter]::ToString($hash.GetHashAndReset()).Replace('-', '').ToLowerInvariant()
		}
	}
	finally { $hash.Dispose() }
}

function Wait-McpActionPulse($Session, [int]$TimeoutSeconds = 15) {
	$deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
	$state = $null
	while ([DateTime]::UtcNow -lt $deadline) {
		$state = Invoke-McpTool $Session 'play.inspect' @{}
		if ($state.actionPulsePending -eq $false) { return $state }
		Start-Sleep -Milliseconds 50
	}
	throw "The previous MCP input pulse did not finish within $TimeoutSeconds seconds. Last state: $($state | ConvertTo-Json -Compress -Depth 8)"
}

function Send-RelayAction($Session, [string]$ActionID, [string]$BindingID, [int]$Frames, [string]$EntityID = '') {
	$previousPulse = Wait-McpActionPulse $Session
	$baselineFrame = [long]$previousPulse.inputFrame
	$result = Invoke-McpTool $Session 'play.send_action' @{
		actionId = $ActionID
		bindingId = $BindingID
		frames = $Frames
	}
	Assert-That ($result.queued -eq $true -and $result.frames -eq $Frames) "MCP did not queue $ActionID/$BindingID."
	$deadline = [DateTime]::UtcNow.AddSeconds(2)
	$state = $null
	$inspectArguments = @{}
	if (-not [string]::IsNullOrWhiteSpace($EntityID)) { $inspectArguments.entityId = $EntityID }
	while ([DateTime]::UtcNow -lt $deadline) {
		$state = Invoke-McpTool $Session 'play.inspect' $inspectArguments
		$inputAction = $state.actions | Where-Object { $_.id -eq $ActionID } | Select-Object -First 1
		if ([long]$state.inputFrame -gt $baselineFrame -and $null -ne $inputAction -and
			($inputAction.pressed -or $inputAction.held -or $inputAction.released)) { return $state }
		if ($state.actionPulsePending -eq $false) { break }
		Start-Sleep -Milliseconds 20
	}
	throw "MCP did not publish '$ActionID/$BindingID' after input frame $baselineFrame. Last state: $($state | ConvertTo-Json -Compress -Depth 8)"
}

function Move-RelayAxisTo($Session, [string]$BindingID, [string]$EntityID, [int]$AxisIndex, [double]$Target, [bool]$AtMost) {
	$deadline = [DateTime]::UtcNow.AddSeconds(30)
	$state = $null
	while ([DateTime]::UtcNow -lt $deadline) {
		$state = Invoke-McpTool $Session 'play.inspect' @{ entityId = $EntityID }
		$coordinate = [double]$state.entity.translation[$AxisIndex]
		if (($AtMost -and $coordinate -le $Target) -or (-not $AtMost -and $coordinate -ge $Target)) { return $state }
		[void](Send-RelayAction $Session 'relay.move' $BindingID 4)
		[void](Wait-McpActionPulse $Session)
	}
	throw "Signal Relay technician did not reach axis $AxisIndex target $Target using $BindingID. Last state: $($state | ConvertTo-Json -Compress -Depth 8)"
}

function Wait-RelayHud($Session, [string]$ExpectedText, [int]$TimeoutSeconds = 20) {
	$deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
	$state = $null
	while ([DateTime]::UtcNow -lt $deadline) {
		$state = Invoke-McpTool $Session 'play.inspect' @{}
		if ($state.runtimeUiText -like "*$ExpectedText*") { return $state }
		Start-Sleep -Milliseconds 100
	}
	throw "Signal Relay did not publish expected runtime UI text '$ExpectedText'. Last state: $($state | ConvertTo-Json -Compress -Depth 8)"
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
	foreach ($name in @('project.create','project.inspect','assets.import_file','prefab.instantiate','scene.inspect','entity.properties.inspect',
			'entity.property.set','scene.save','play.start','play.inspect','play.stop',
			'entity.components.available','entity.component.add',
			'play.actions.list','play.send_action','build.profile.create','build.profile.configure','build.template.select','build.profile.save',
			'build.validate','build.export.start','build.export.status','ui.open','ui.inspect','ui.set_text','ui.save','ui.undo','ui.redo')) {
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
$GameplayInputProject = (Resolve-Path -LiteralPath $GameplayInputProject).Path
$RuntimeUIProject = (Resolve-Path -LiteralPath $RuntimeUIProject).Path
$SignalRelayProject = (Resolve-Path -LiteralPath $SignalRelayProject).Path
$PythonExecutable = (Resolve-Path -LiteralPath $PythonExecutable).Path
$PackageAcceptanceScript = (Resolve-Path -LiteralPath $PackageAcceptanceScript).Path
$TestRoot = [System.IO.Path]::GetFullPath($TestRoot)
Assert-That (Test-Path -LiteralPath $ProxyPath -PathType Leaf) 'Proxy executable is unavailable.'
Assert-That (Test-Path -LiteralPath $EditorPath -PathType Leaf) 'Editor executable is unavailable.'
Assert-That (Test-Path -LiteralPath $SourceProject -PathType Leaf) 'Source fixture project is unavailable.'
Assert-That (Test-Path -LiteralPath $GameplayInputProject -PathType Leaf) 'Gameplay input fixture project is unavailable.'
Assert-That (Test-Path -LiteralPath $RuntimeUIProject -PathType Leaf) 'Runtime UI fixture project is unavailable.'
Assert-That (Test-Path -LiteralPath $SignalRelayProject -PathType Leaf) 'Signal Relay fixture project is unavailable.'
Assert-That (Test-Path -LiteralPath $PythonExecutable -PathType Leaf) 'Python package acceptance runtime is unavailable.'
Assert-That (Test-Path -LiteralPath $PackageAcceptanceScript -PathType Leaf) 'Package acceptance script is unavailable.'

function Get-PeMachine([string]$Path) {
	$stream = [System.IO.File]::OpenRead($Path)
	try {
		$reader = [System.IO.BinaryReader]::new($stream)
		try {
			if ($reader.ReadUInt16() -ne 0x5A4D) { throw "Not a PE image: $Path" }
			$stream.Position = 0x3C
			$peOffset = $reader.ReadInt32()
			if ($peOffset -lt 0x40 -or $peOffset -gt ($stream.Length - 6)) { throw "Invalid PE header offset: $Path" }
			$stream.Position = $peOffset
			if ($reader.ReadUInt32() -ne 0x00004550) { throw "Invalid PE signature: $Path" }
			return $reader.ReadUInt16()
		} finally { $reader.Dispose() }
	} finally { $stream.Dispose() }
}

function Initialize-McpVulkanRuntime([string]$RunRoot) {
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
	if ($vulkanLoader -ne [IntPtr]::Zero) {
		[void][PulseForgeVulkanRuntimeProbe]::FreeLibrary($vulkanLoader)
		[Console]::WriteLine('PULSEFORGE_EDITOR_MCP_VULKAN_RUNTIME=PASS; provider=system')
		return $true
	}

	$loaderError = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
	if ($env:PROCESSOR_ARCHITECTURE -ne 'AMD64') {
		[Console]::WriteLine("PULSEFORGE_EDITOR_MCP_WORKFLOW=SKIPPED; x64 SwiftShader unavailable for process architecture $env:PROCESSOR_ARCHITECTURE (Win32 error $loaderError).")
		return $false
	}
	$chromeRoots = @(
		(Join-Path $env:ProgramFiles 'Google/Chrome/Application'),
		(Join-Path ${env:ProgramFiles(x86)} 'Google/Chrome/Application')
	)
	$chromeRoot = $chromeRoots | Where-Object {
		Test-Path -LiteralPath (Join-Path $_ 'chrome.exe') -PathType Leaf
	} | Select-Object -First 1
	if (-not $chromeRoot) {
		[Console]::WriteLine("PULSEFORGE_EDITOR_MCP_WORKFLOW=SKIPPED; no installed Chrome SwiftShader runtime (Win32 error $loaderError).")
		return $false
	}
	$swiftShaderCandidates = @((Join-Path $chromeRoot 'vk_swiftshader.dll'))
	$chromeVersions = Get-ChildItem -LiteralPath $chromeRoot -Directory |
		Where-Object { $_.Name -match '^\d+(\.\d+){2,}$' } |
		Sort-Object { [version]$_.Name } -Descending
	foreach ($versionDirectory in $chromeVersions) {
		$swiftShaderCandidates += Join-Path $versionDirectory.FullName 'vk_swiftshader.dll'
	}
	$swiftShaderSource = $swiftShaderCandidates | Where-Object {
		Test-Path -LiteralPath $_ -PathType Leaf
	} | Select-Object -First 1
	if (-not $swiftShaderSource) {
		[Console]::WriteLine("PULSEFORGE_EDITOR_MCP_WORKFLOW=SKIPPED; Chrome has no SwiftShader runtime (Win32 error $loaderError).")
		return $false
	}
	if ((Get-PeMachine -Path $swiftShaderSource) -ne 0x8664) {
		throw "Chrome SwiftShader is not an x64 PE image: $swiftShaderSource"
	}

	$runtimeDirectory = Join-Path $RunRoot 'SwiftShader Vulkan Runtime'
	New-Item -ItemType Directory -Path $runtimeDirectory | Out-Null
	$runtimeLibrary = Join-Path $runtimeDirectory 'vulkan-1.dll'
	Copy-Item -LiteralPath $swiftShaderSource -Destination $runtimeLibrary
	$sourceHash = (Get-FileHash -LiteralPath $swiftShaderSource -Algorithm SHA256).Hash.ToLowerInvariant()
	$copyHash = (Get-FileHash -LiteralPath $runtimeLibrary -Algorithm SHA256).Hash.ToLowerInvariant()
	if ($sourceHash -ne $copyHash -or (Get-Item -LiteralPath $runtimeLibrary).Length -lt 1MB) {
		throw 'The isolated SwiftShader Vulkan runtime copy failed its integrity or size check.'
	}
	$env:PATH = $runtimeDirectory + [System.IO.Path]::PathSeparator + $env:PATH
	$vulkanLoader = [PulseForgeVulkanRuntimeProbe]::LoadLibrary($runtimeLibrary)
	if ($vulkanLoader -eq [IntPtr]::Zero) {
		$runtimeError = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
		throw "Chrome SwiftShader Vulkan runtime failed to load (Win32 error $runtimeError): $runtimeLibrary"
	}
	[void][PulseForgeVulkanRuntimeProbe]::FreeLibrary($vulkanLoader)
	[Console]::WriteLine("PULSEFORGE_EDITOR_MCP_VULKAN_RUNTIME=PASS; provider=Chrome SwiftShader; sha256=$sourceHash; runtime=isolated")
	return $true
}

New-Item -ItemType Directory -Force -Path $TestRoot | Out-Null
$runRoot = Join-Path $TestRoot ('run-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $runRoot | Out-Null
if ($env:OS -eq 'Windows_NT') {
	try {
		if (-not (Initialize-McpVulkanRuntime $runRoot)) {
			Remove-Item -LiteralPath $runRoot -Recurse -Force
			exit 77
		}
	} catch {
		if (Test-Path -LiteralPath $runRoot) { Remove-Item -LiteralPath $runRoot -Recurse -Force }
		throw
	}
}

try {
	$initialRoot = Join-Path $runRoot 'Selected Project'
	New-Item -ItemType Directory -Path $initialRoot | Out-Null
	Get-ChildItem -LiteralPath (Split-Path -Parent $SourceProject) -Force | Where-Object {
		$_.Name -ne '.pulseforge' -and $_.Name -ne '__pycache__'
	} | ForEach-Object {
		Copy-Item -LiteralPath $_.FullName -Destination $initialRoot -Recurse -Force
	}
	$gameplayRoot = Join-Path $initialRoot 'GameplayInput'
	New-Item -ItemType Directory -Path $gameplayRoot | Out-Null
	Get-ChildItem -LiteralPath (Split-Path -Parent $GameplayInputProject) -Force | Where-Object {
		$_.Name -ne '.pulseforge' -and $_.Name -ne '__pycache__'
	} | ForEach-Object {
		Copy-Item -LiteralPath $_.FullName -Destination $gameplayRoot -Recurse -Force
	}
	$runtimeUIRoot = Join-Path $initialRoot 'RuntimeUI'
	New-Item -ItemType Directory -Path $runtimeUIRoot | Out-Null
	Get-ChildItem -LiteralPath (Split-Path -Parent $RuntimeUIProject) -Force | Where-Object {
		$_.Name -ne '.pulseforge' -and $_.Name -ne '__pycache__'
	} | ForEach-Object {
		Copy-Item -LiteralPath $_.FullName -Destination $runtimeUIRoot -Recurse -Force
	}
	$signalRelayRoot = Join-Path $initialRoot 'SignalRelay'
	New-Item -ItemType Directory -Path $signalRelayRoot | Out-Null
	$signalRelaySourceRoot = Split-Path -Parent $SignalRelayProject
	if (@(Get-ChildItem -LiteralPath $signalRelaySourceRoot -Force -Recurse | Where-Object {
		($_.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0
	}).Count -gt 0) { throw 'Signal Relay source fixture contains a reparse point.' }
	Get-ChildItem -LiteralPath $signalRelaySourceRoot -Force | Where-Object {
		$_.Name -ne '.pulseforge' -and $_.Name -ne '__pycache__' -and $_.Name -ne 'Build'
	} | ForEach-Object {
		Copy-Item -LiteralPath $_.FullName -Destination $signalRelayRoot -Recurse -Force
	}
	if (@(Get-ChildItem -LiteralPath $signalRelayRoot -Force -Recurse | Where-Object {
		($_.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0
	}).Count -gt 0) { throw 'Signal Relay disposable copy contains a reparse point.' }
	$initialProject = Join-Path $initialRoot (Split-Path -Leaf $SourceProject)
	$userData = Join-Path $runRoot 'User Data'
	$settings = Join-Path $runRoot 'Editor Settings'
	New-Item -ItemType Directory -Path $userData,$settings | Out-Null
	# The source fixture may be nested under Samples/VisualValidation; find the common Samples root.
	$sampleDirectory = Split-Path -Parent $SourceProject
	$prefabSource = $null
	while ($sampleDirectory) {
		$candidatePrefab = Join-Path $sampleDirectory 'SignalRelay\Assets\Prefabs\RelayModule.prefab'
		if (Test-Path -LiteralPath $candidatePrefab -PathType Leaf) {
			$prefabSource = $candidatePrefab
			break
		}
		$parentDirectory = Split-Path -Parent $sampleDirectory
		if ($parentDirectory -eq $sampleDirectory) { break }
		$sampleDirectory = $parentDirectory
	}
	Assert-That (-not [string]::IsNullOrWhiteSpace($prefabSource)) 'SignalRelay Prefab fixture is unavailable beneath the source sample.'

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
		$importedPrefab = Invoke-McpTool $first 'assets.import_file' @{
			projectId = $project.projectId
			sourcePath = $prefabSource
			destinationPath = 'Assets/RelayModule.prefab'
		}
		Assert-That (-not [string]::IsNullOrWhiteSpace($importedPrefab.assetId) -and
			$importedPrefab.projectRelativePath -eq 'Assets/RelayModule.prefab') 'MCP did not register the imported Prefab in the disposable project.'

		$before = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		$cube = $before.entities | Where-Object { $_.name -eq 'Starter Cube' } | Select-Object -First 1
		Assert-That ($null -ne $cube) 'Starter3D scene is missing the expected cube.'
		$createdEntity = Invoke-McpTool $first 'scene.create_entity' @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			expectedRevision = $before.revision
			name = 'MCP Added Component'
		}
		Assert-That ($createdEntity.created -eq $true -and
			-not [string]::IsNullOrWhiteSpace($createdEntity.entityId)) 'MCP did not create an entity before adding a component.'
		$availableComponents = Invoke-McpTool $first 'entity.components.available' @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			entityId = $createdEntity.entityId
		}
		$pointLightOption = $availableComponents.components | Where-Object { $_.componentId -eq 'pointLight' } | Select-Object -First 1
		Assert-That ($availableComponents.allowed -eq $true -and $null -ne $pointLightOption) 'MCP component discovery did not offer Point Light on the new entity.'
		$addedComponent = Invoke-McpTool $first 'entity.component.add' @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			expectedRevision = $createdEntity.revision
			entityId = $createdEntity.entityId
			componentId = 'pointLight'
		}
		Assert-That ($addedComponent.changed -eq $true -and $addedComponent.componentId -eq 'pointLight' -and
			$addedComponent.dirty -eq $true -and $addedComponent.canUndo -eq $true) 'MCP Point Light addition did not use scene history.'
		$afterComponent = Invoke-McpTool $first 'entity.components.available' @{
			projectId = $project.projectId
			sceneId = $before.sceneId
			entityId = $createdEntity.entityId
		}
		Assert-That (@($afterComponent.components | Where-Object { $_.componentId -eq 'pointLight' }).Count -eq 0) 'MCP still offered Point Light after adding it.'
		$before = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		$cube = $before.entities | Where-Object { $_.name -eq 'Starter Cube' } | Select-Object -First 1
		Assert-That ($null -ne $cube) 'Starter Cube disappeared after MCP component addition.'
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
		$beforePrefab = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		$instantiated = Invoke-McpTool $first 'prefab.instantiate' @{
			projectId = $project.projectId
			sceneId = $beforePrefab.sceneId
			expectedRevision = $beforePrefab.revision
			prefabAssetId = $importedPrefab.assetId
		}
		Assert-That ($instantiated.created -eq $true -and $instantiated.prefabAssetId -eq $importedPrefab.assetId -and
			$instantiated.sourceEntityCount -ge 1 -and -not [string]::IsNullOrWhiteSpace($instantiated.instanceId) -and
			-not [string]::IsNullOrWhiteSpace($instantiated.rootEntityId)) 'MCP did not create a linked Prefab instance.'
		$sceneWithPrefab = Invoke-McpTool $first 'scene.inspect' @{ limit = 32 }
		$prefabRoot = $sceneWithPrefab.entities | Where-Object { $_.entityId -eq $instantiated.rootEntityId } | Select-Object -First 1
		Assert-That ($null -ne $prefabRoot -and $sceneWithPrefab.revision -eq $instantiated.revision -and
			$sceneWithPrefab.dirty -eq $true) 'Instantiated Prefab root was not present in the edited scene history.'
		$prefabSaved = Invoke-McpTool $first 'scene.save' @{
			projectId = $project.projectId
			sceneId = $beforePrefab.sceneId
			expectedRevision = $instantiated.revision
		}
		Assert-That ($prefabSaved.dirty -eq $false) 'MCP did not save the linked Prefab instance.'
	}
	finally { Stop-McpSession $first }

	$createdProjectFile = Join-Path $initialRoot 'Agent Workflow\Agent Workflow.pfproj'
	$reopened = New-McpSession $createdProjectFile $initialRoot $userData $settings
	try {
		Start-McpSession $reopened
		$projectAfterOpen = Invoke-McpTool $reopened 'project.inspect' @{}
		$sceneAfterOpen = Invoke-McpTool $reopened 'scene.inspect' @{ limit = 32 }
		$cubeAfterOpen = $sceneAfterOpen.entities | Where-Object { $_.name -eq 'Starter Cube' } | Select-Object -First 1
		$addedEntityAfterOpen = $sceneAfterOpen.entities | Where-Object { $_.entityId -eq $createdEntity.entityId } | Select-Object -First 1
		$prefabRootAfterOpen = $sceneAfterOpen.entities | Where-Object { $_.entityId -eq $instantiated.rootEntityId } | Select-Object -First 1
		Assert-That ($null -ne $cubeAfterOpen -and $cubeAfterOpen.entityId -eq $identity.entityId) 'Entity identity changed after reopening.'
		Assert-That (($cubeAfterOpen.transform.translation -join ',') -eq '2.25,0.5,-1.75' -and $sceneAfterOpen.dirty -eq $false) 'Saved edit did not survive a fresh Editor process.'
		Assert-That ($null -ne $prefabRootAfterOpen) 'Linked Prefab root did not survive a fresh Editor process.'
		Assert-That ($null -ne $addedEntityAfterOpen -and $addedEntityAfterOpen.name -eq 'MCP Added Component') 'MCP-created entity did not survive a fresh Editor process.'
		$addedEntityProperties = Invoke-McpTool $reopened 'entity.properties.inspect' @{
			projectId = $projectAfterOpen.projectId
			sceneId = $sceneAfterOpen.sceneId
			entityId = $createdEntity.entityId
		}
		Assert-That (@($addedEntityProperties.properties | Where-Object { $_.componentId -eq 'pointLight' }).Count -gt 0) 'MCP-added Point Light did not survive save and reopen.'
		Assert-That ($projectAfterOpen.projectId -eq $project.projectId) 'Project identity changed after reopening.'
	}
	finally { Stop-McpSession $reopened }
	$persistedScenePath = Join-Path (Split-Path -Parent $createdProjectFile) 'Assets\Main.scene'
	$persistedScene = Get-Content -LiteralPath $persistedScenePath -Raw | ConvertFrom-Json
	$persistedPrefabRoot = $persistedScene.entities | Where-Object { $_.uuid -eq $instantiated.rootEntityId } | Select-Object -First 1
	Assert-That ($null -ne $persistedPrefabRoot -and $persistedPrefabRoot.prefabInstance.asset -eq $importedPrefab.assetId -and
		$persistedPrefabRoot.prefabInstance.instance -eq $instantiated.instanceId -and
		$persistedPrefabRoot.prefabInstance.sourceEntities.Count -eq $instantiated.sourceEntityCount) 'Saved scene did not preserve the linked Prefab asset and instance identity.'

	$gameplayProject = Join-Path $gameplayRoot (Split-Path -Leaf $GameplayInputProject)
	$gameplay = New-McpSession $gameplayProject $gameplayRoot $userData $settings
	try {
		Start-McpSession $gameplay
		$gameplayProjectInfo = Invoke-McpTool $gameplay 'project.inspect' @{}
		Assert-That ($gameplayProjectInfo.projectFile -eq 'GameplayInput.pfproj') 'Gameplay MCP session opened an unexpected project.'
		$actionCatalog = Invoke-McpTool $gameplay 'play.actions.list' @{ offset = 0; limit = 128 }
		$moveBinding = $actionCatalog.bindings | Where-Object {
			$_.actionId -eq 'Move' -and $_.pulseable -eq $true -and $_.primaryControl -eq 'Key.D'
		} | Select-Object -First 1
		Assert-That ($null -ne $moveBinding -and $moveBinding.bindingId -eq 'move.right') 'MCP action discovery did not expose Gameplay Move on D.'
		$gameplayStarted = Invoke-McpTool $gameplay 'play.start' @{}
		Assert-That ($gameplayStarted.running -eq $true) 'GameplayInput Play did not start through MCP.'
		$action = Invoke-McpTool $gameplay 'play.send_action' @{
			actionId = $moveBinding.actionId
			bindingId = $moveBinding.bindingId
			frames = 120
		}
		Assert-That ($action.queued -eq $true -and $action.frames -eq 120) 'MCP did not queue the bounded gameplay action.'
		$gameplayState = $null
		$actionDeadline = [DateTime]::UtcNow.AddSeconds(20)
		while ([DateTime]::UtcNow -lt $actionDeadline) {
			Start-Sleep -Milliseconds 100
			$gameplayState = Invoke-McpTool $gameplay 'play.inspect' @{ entityId = 'a9822000-0000-4000-8000-000000000002' }
			if ($gameplayState.entity.translation[0] -gt 0.0) { break }
		}
		Assert-That ($gameplayState.entity.translation[0] -gt 0.0) 'The named Move action did not change the live gameplay entity.'
		Assert-That ($gameplayState.scriptDiagnosticCount -eq 0) 'GameplayInput reported script diagnostics after the MCP action.'
		$gameplayStopped = Invoke-McpTool $gameplay 'play.stop' @{}
		Assert-That ($gameplayStopped.running -eq $false) 'GameplayInput Play did not stop through MCP.'

		$createdProfile = Invoke-McpTool $gameplay 'build.profile.create' @{}
		Assert-That ($null -ne $createdProfile.profile) 'Build Profiles did not create a profile through MCP.'
		$templatePath = Join-Path (Split-Path -Parent $EditorPath) 'PulseForgePlayerTemplate.json'
		Assert-That (Test-Path -LiteralPath $templatePath -PathType Leaf) 'The matching Player template descriptor is unavailable.'
		$templateDescriptor = Get-Content -LiteralPath $templatePath -Raw | ConvertFrom-Json
		$targetPlatform = ([string]$templateDescriptor.targetPlatform).ToLowerInvariant()
		$architecture = ([string]$templateDescriptor.architecture).ToLowerInvariant()
		$configuration = [string]$templateDescriptor.configuration
		$configured = Invoke-McpTool $gameplay 'build.profile.configure' @{
			displayName = 'MCP GameplayInput Acceptance'
			targetPlatform = $targetPlatform
			architecture = $architecture
			configuration = $configuration
			startupSceneId = 'a9822000-0000-4000-8000-000000000001'
			dynamicRootIds = @()
			defaultOutputPath = 'Build/Exports/McpGameplayInput'
			window = @{ width = 960; height = 540 }
		}
		Assert-That ($configured.profile.targetPlatform -eq $targetPlatform -and $configured.profile.configuration -eq $configuration) 'MCP did not configure the export to match the local Player template.'
		$template = Invoke-McpTool $gameplay 'build.template.select' @{ descriptorPath = $templatePath }
		$selectedTemplatePath = [System.IO.Path]::GetFullPath([string]$template.templateDescriptor)
		$expectedTemplatePath = [System.IO.Path]::GetFullPath($templatePath)
		Assert-That ([string]::Equals($selectedTemplatePath, $expectedTemplatePath, [StringComparison]::OrdinalIgnoreCase)) 'MCP did not select the local Player template.'
		$savedProfile = Invoke-McpTool $gameplay 'build.profile.save' @{ projectRelativePath = 'McpGameplayInput.pfbuildprofile' }
		Assert-That ($savedProfile.profilePath -ne '') 'MCP did not save the build profile through the project service.'
		$validation = Invoke-McpTool $gameplay 'build.validate' @{}
		Assert-That ($validation.valid -eq $true -and $validation.savedContentReady -eq $true) 'MCP export validation rejected the saved GameplayInput project.'
		$export = Invoke-McpTool $gameplay 'build.export.start' @{}
		Assert-That ($null -ne $export.export) 'MCP did not start the Build Profiles export.'
		$exportDeadline = [DateTime]::UtcNow.AddMinutes(8)
		while ($export.export.running -and [DateTime]::UtcNow -lt $exportDeadline) {
			Start-Sleep -Milliseconds 500
			$export = Invoke-McpTool $gameplay 'build.export.status' @{}
		}
		Assert-That (-not $export.export.running -and $export.export.phase -eq 'complete') "MCP export did not complete: $($export.export.error); $($export.export.logTail)"
		$publishedOutput = [string]$export.export.publishedOutput
		Assert-That (-not [string]::IsNullOrWhiteSpace($publishedOutput) -and (Test-Path -LiteralPath $publishedOutput -PathType Container)) 'Completed MCP export did not publish its package directory.'
		Assert-That (Test-Path -LiteralPath (Join-Path $publishedOutput 'PulseForgeCookedGame.exe') -PathType Leaf) 'MCP package is missing the cooked Player executable.'
	}
	finally { Stop-McpSession $gameplay }

	$signalRelayProjectFile = Join-Path $signalRelayRoot (Split-Path -Leaf $SignalRelayProject)
	$signalRelayAuthoring = New-McpSession $signalRelayProjectFile $signalRelayRoot $userData $settings
	try {
		Start-McpSession $signalRelayAuthoring
		$signalProject = Invoke-McpTool $signalRelayAuthoring 'project.inspect' @{}
		Assert-That ($signalProject.projectFile -eq 'SignalRelay.pfproj' -and
			$signalProject.startupSceneId -eq 'a7100000-0000-4000-8000-000000000010') 'MCP did not identify the selected Signal Relay project and startup scene.'
		$signalScene = Invoke-McpTool $signalRelayAuthoring 'scene.inspect' @{ limit = 64 }
		Assert-That ($signalScene.sceneId -eq $signalProject.startupSceneId -and $signalScene.dirty -eq $false) 'Signal Relay did not open as a clean authored scene.'
		$light = $signalScene.entities | Where-Object { $_.entityId -eq 'a7110000-0000-4000-8000-000000000011' } | Select-Object -First 1
		Assert-That ($null -ne $light -and $light.name -eq 'Station Key Light') 'Signal Relay authoring did not find the stable key-light entity.'
		$lightProperties = Invoke-McpTool $signalRelayAuthoring 'entity.properties.inspect' @{
			projectId = $signalProject.projectId
			sceneId = $signalScene.sceneId
			entityId = $light.entityId
		}
		$translationProperty = $lightProperties.properties | Where-Object {
			$_.componentId -eq 'transform' -and $_.propertyId -eq 'translation' -and $_.editable
		} | Select-Object -First 1
		Assert-That ($null -ne $translationProperty) 'MCP property discovery did not expose Signal Relay key-light translation.'
		$lightEdit = Invoke-McpTool $signalRelayAuthoring 'entity.property.set' @{
			projectId = $signalProject.projectId
			sceneId = $signalScene.sceneId
			entityId = $light.entityId
			expectedRevision = $signalScene.revision
			componentId = 'transform'
			propertyId = 'translation'
			value = [double[]]@(0.25, 8.0, 1.0)
		}
		Assert-That ($lightEdit.changed -eq $true -and $lightEdit.dirty -eq $true -and $lightEdit.canUndo -eq $true) 'Signal Relay authoring did not commit the scene property edit to the document history.'
		$savedRelayScene = Invoke-McpTool $signalRelayAuthoring 'scene.save' @{
			projectId = $signalProject.projectId
			sceneId = $signalScene.sceneId
			expectedRevision = $lightEdit.revision
		}
		Assert-That ($savedRelayScene.dirty -eq $false) 'Signal Relay scene save did not establish a clean savepoint.'
	}
	finally { Stop-McpSession $signalRelayAuthoring }

	$signalRelayPlay = New-McpSession $signalRelayProjectFile $signalRelayRoot $userData $settings
	try {
		Start-McpSession $signalRelayPlay
		$reopenedProject = Invoke-McpTool $signalRelayPlay 'project.inspect' @{}
		$reopenedScene = Invoke-McpTool $signalRelayPlay 'scene.inspect' @{ limit = 64 }
		$reopenedLight = $reopenedScene.entities | Where-Object { $_.entityId -eq 'a7110000-0000-4000-8000-000000000011' } | Select-Object -First 1
		Assert-That ($reopenedProject.projectId -eq $signalProject.projectId -and
			$reopenedScene.sceneId -eq $signalScene.sceneId -and $reopenedScene.dirty -eq $false) 'Signal Relay identity or clean savepoint changed after a fresh Editor process.'
		Assert-That ($null -ne $reopenedLight -and $reopenedLight.transform.translation.Count -eq 3 -and
			[math]::Abs([double]$reopenedLight.transform.translation[0] - 0.25) -lt 0.000001 -and
			[math]::Abs([double]$reopenedLight.transform.translation[1] - 8.0) -lt 0.000001 -and
			[math]::Abs([double]$reopenedLight.transform.translation[2] - 1.0) -lt 0.000001) 'MCP-authored key-light edit did not persist through save and reopen.'

		$actionCatalog = Invoke-McpTool $signalRelayPlay 'play.actions.list' @{ offset = 0; limit = 128 }
		foreach ($binding in @(
			@{ Action = 'relay.interact'; Binding = 'relay.interact.space' },
			@{ Action = 'relay.move'; Binding = 'relay.move.d' },
			@{ Action = 'relay.move'; Binding = 'relay.move.w' },
			@{ Action = 'relay.move'; Binding = 'relay.move.s' },
			@{ Action = 'relay.retry'; Binding = 'relay.retry.r' }
		)) {
			$found = $actionCatalog.bindings | Where-Object {
				$_.actionId -eq $binding.Action -and $_.bindingId -eq $binding.Binding -and $_.pulseable
			} | Select-Object -First 1
			Assert-That ($null -ne $found) "MCP gameplay action discovery omitted $($binding.Action)/$($binding.Binding)."
		}
		$relayStarted = Invoke-McpTool $signalRelayPlay 'play.start' @{}
		Assert-That ($relayStarted.running -eq $true) 'Signal Relay did not start through MCP Play.'
		$runtimeState = Wait-RelayHud $signalRelayPlay 'POWER MODULES  0 / 2    SCORE 000'
		Assert-That ($runtimeState.scriptDiagnosticCount -eq 0) 'Signal Relay reported script diagnostics at round start.'

		[void](Send-RelayAction $signalRelayPlay 'relay.interact' 'relay.interact.space' 1)
		$runtimeState = Wait-RelayHud $signalRelayPlay 'POWER MODULES  1 / 2    SCORE 050'
		$relayPlayer = Move-RelayAxisTo $signalRelayPlay 'relay.move.d' 'a7110000-0000-4000-8000-000000000013' 0 2.0 $false
		$relayPlayer = Move-RelayAxisTo $signalRelayPlay 'relay.move.s' 'a7110000-0000-4000-8000-000000000013' 2 1.5 $false
		$playerX = [double]$relayPlayer.entity.translation[0]
		$playerZ = [double]$relayPlayer.entity.translation[2]
		$secondModuleDistanceSquared = [math]::Pow(($playerX - 3.0), 2) + [math]::Pow(($playerZ - 2.0), 2)
		Assert-That ($secondModuleDistanceSquared -le 6.25 -and $relayPlayer.scriptDiagnosticCount -eq 0) `
			'Signal Relay technician did not reach the second objective interaction radius without script diagnostics.'
		$secondInteraction = Send-RelayAction $signalRelayPlay 'relay.interact' 'relay.interact.space' 1 `
			'a7110000-0000-4000-8000-000000000013'
		$secondInteractAction = $secondInteraction.actions | Where-Object { $_.id -eq 'relay.interact' } | Select-Object -First 1
		$secondPlayerPosition = $secondInteraction.entity.translation
		$secondModuleDistanceSquared = [math]::Pow(([double]$secondPlayerPosition[0] - 3.0), 2) +
			[math]::Pow(([double]$secondPlayerPosition[2] - 2.0), 2)
		Write-Output ("SIGNAL_RELAY_SECOND_INTERACT frame={0} pressed={1} held={2} released={3} position=({4},{5}) distanceSquared={6}" -f
			$secondInteraction.inputFrame, $secondInteractAction.pressed, $secondInteractAction.held,
			$secondInteractAction.released, $secondPlayerPosition[0], $secondPlayerPosition[2], $secondModuleDistanceSquared)
		Assert-That (($secondInteractAction.pressed -or $secondInteractAction.held -or $secondInteractAction.released) -and
			$secondModuleDistanceSquared -le 6.25) 'The second interaction pulse was not observable inside the second module radius.'
		$runtimeState = Wait-RelayHud $signalRelayPlay 'POWER MODULES  2 / 2    SCORE 100'
		$relayPlayer = Move-RelayAxisTo $signalRelayPlay 'relay.move.w' 'a7110000-0000-4000-8000-000000000013' 2 -2.0 $true
		$relayDx = [double]$relayPlayer.entity.translation[0] - 3.0
		$relayDz = [double]$relayPlayer.entity.translation[2] + 3.0
		Assert-That (($relayDx * $relayDx + $relayDz * $relayDz) -le 6.25 -and $relayPlayer.scriptDiagnosticCount -eq 0) `
			'Signal Relay technician did not reach the relay interaction radius without script diagnostics.'
		[void](Send-RelayAction $signalRelayPlay 'relay.interact' 'relay.interact.space' 1)
		$runtimeState = Wait-RelayHud $signalRelayPlay 'SIGNAL RESTORED  -  FINAL SCORE 200  -  PRESS R'
		Assert-That ($runtimeState.scriptDiagnosticCount -eq 0) 'Signal Relay reported script diagnostics after the round completed.'
		[void](Send-RelayAction $signalRelayPlay 'relay.retry' 'relay.retry.r' 1)
		$runtimeState = Wait-RelayHud $signalRelayPlay 'POWER MODULES  0 / 2    SCORE 000'
		$relayStopped = Invoke-McpTool $signalRelayPlay 'play.stop' @{}
		Assert-That ($relayStopped.running -eq $false) 'Signal Relay Play did not stop through MCP.'

		$createdProfile = Invoke-McpTool $signalRelayPlay 'build.profile.create' @{}
		Assert-That ($null -ne $createdProfile.profile) 'Signal Relay Build Profiles did not create a profile through MCP.'
		$templatePath = Join-Path (Split-Path -Parent $EditorPath) 'PulseForgePlayerTemplate.json'
		Assert-That (Test-Path -LiteralPath $templatePath -PathType Leaf) 'The matching Player template descriptor is unavailable.'
		$templateDescriptor = Get-Content -LiteralPath $templatePath -Raw | ConvertFrom-Json
		$targetPlatform = ([string]$templateDescriptor.targetPlatform).ToLowerInvariant()
		$architecture = ([string]$templateDescriptor.architecture).ToLowerInvariant()
		$configuration = [string]$templateDescriptor.configuration
		$configured = Invoke-McpTool $signalRelayPlay 'build.profile.configure' @{
			displayName = 'MCP Signal Relay Acceptance'
			targetPlatform = $targetPlatform
			architecture = $architecture
			configuration = $configuration
			startupSceneId = $signalProject.startupSceneId
			dynamicRootIds = @('a7100000-0000-4000-8000-000000000021')
			defaultOutputPath = 'Build/Exports/McpSignalRelay'
			window = @{ width = 960; height = 540 }
		}
		Assert-That ($configured.profile.targetPlatform -eq $targetPlatform -and $configured.profile.configuration -eq $configuration) 'MCP did not configure Signal Relay export to match the local Player template.'
		$template = Invoke-McpTool $signalRelayPlay 'build.template.select' @{ descriptorPath = $templatePath }
		$selectedTemplatePath = [System.IO.Path]::GetFullPath([string]$template.templateDescriptor)
		$expectedTemplatePath = [System.IO.Path]::GetFullPath($templatePath)
		Assert-That ([string]::Equals($selectedTemplatePath, $expectedTemplatePath, [StringComparison]::OrdinalIgnoreCase)) 'MCP did not select the local Player template.'
		$savedProfile = Invoke-McpTool $signalRelayPlay 'build.profile.save' @{ projectRelativePath = 'McpSignalRelay.pfbuildprofile' }
		Assert-That ($savedProfile.profilePath -ne '') 'MCP did not save the Signal Relay Build Profile through the project service.'
		$validation = Invoke-McpTool $signalRelayPlay 'build.validate' @{}
		Assert-That ($validation.valid -eq $true -and $validation.savedContentReady -eq $true) 'MCP export validation rejected the saved Signal Relay project.'
		$export = Invoke-McpTool $signalRelayPlay 'build.export.start' @{}
		Assert-That ($null -ne $export.export) 'MCP did not start the Signal Relay Build Profiles export.'
		$exportDeadline = [DateTime]::UtcNow.AddMinutes(8)
		while ($export.export.running -and [DateTime]::UtcNow -lt $exportDeadline) {
			Start-Sleep -Milliseconds 500
			$export = Invoke-McpTool $signalRelayPlay 'build.export.status' @{}
		}
		Assert-That (-not $export.export.running -and $export.export.phase -eq 'complete') "MCP Signal Relay export did not complete: $($export.export.error); $($export.export.logTail)"
		$publishedOutput = [string]$export.export.publishedOutput
		Assert-That (-not [string]::IsNullOrWhiteSpace($publishedOutput) -and (Test-Path -LiteralPath $publishedOutput -PathType Container)) 'MCP Signal Relay export did not publish its package directory.'
		$playerName = [System.IO.Path]::GetFileName([string]$templateDescriptor.entrypoint)
		if ([string]::IsNullOrWhiteSpace($playerName)) { $playerName = 'PulseForgeCookedGame.exe' }
		Assert-That (Test-Path -LiteralPath (Join-Path $publishedOutput $playerName) -PathType Leaf) 'MCP Signal Relay package is missing the Player executable.'
	}
	finally { Stop-McpSession $signalRelayPlay }

	$ownedPackageCopy = Join-Path $runRoot 'MCP Signal Relay Published Package'
	$packageIdentity = Get-PackageDigest $publishedOutput
	Copy-Item -LiteralPath $publishedOutput -Destination $ownedPackageCopy -Recurse
	$copiedPackageIdentity = Get-PackageDigest $ownedPackageCopy
	Assert-That ($packageIdentity.FileCount -eq $copiedPackageIdentity.FileCount -and
		$packageIdentity.Sha256 -eq $copiedPackageIdentity.Sha256) 'MCP-exported package copy differs from the Build Profiles publication.'
	$normalizedRunRoot = [System.IO.Path]::GetFullPath($runRoot).TrimEnd([System.IO.Path]::DirectorySeparatorChar) +
		[System.IO.Path]::DirectorySeparatorChar
	$normalizedSignalRoot = [System.IO.Path]::GetFullPath($signalRelayRoot).TrimEnd([System.IO.Path]::DirectorySeparatorChar) +
		[System.IO.Path]::DirectorySeparatorChar
	Assert-That ($normalizedSignalRoot.StartsWith($normalizedRunRoot, [StringComparison]::OrdinalIgnoreCase)) 'Refusing to remove a Signal Relay source path outside the private workflow fixture.'
	Assert-That (-not ([System.IO.Path]::GetFullPath($ownedPackageCopy) + [System.IO.Path]::DirectorySeparatorChar).StartsWith($normalizedSignalRoot, [StringComparison]::OrdinalIgnoreCase)) 'Relocation copy unexpectedly remains inside the Signal Relay source project.'
	Remove-Item -LiteralPath $signalRelayRoot -Recurse -Force
	Assert-That (-not (Test-Path -LiteralPath $signalRelayRoot)) 'Signal Relay source project remained after the exported package was isolated.'
	[Console]::WriteLine("MCP_SIGNAL_RELAY_PACKAGE_SOURCE_REMOVED=PASS; files=$($packageIdentity.FileCount); sha256=$($packageIdentity.Sha256)")
	& $PythonExecutable $PackageAcceptanceScript --scenario signal-relay-offline --existing-package $ownedPackageCopy
	if ($LASTEXITCODE -ne 0) { throw "Relocated MCP-produced Signal Relay package acceptance failed with exit code $LASTEXITCODE." }

	$runtimeUIProjectFile = Join-Path $runtimeUIRoot (Split-Path -Leaf $RuntimeUIProject)
	$runtimeUI = New-McpSession $runtimeUIProjectFile $runtimeUIRoot $userData $settings
	try {
		Start-McpSession $runtimeUI
		$assetId = 'b0180000-0000-4000-8000-000000000030'
		$elementId = 'b0180000-0000-4000-8000-000000000102'
		$openedUI = Invoke-McpTool $runtimeUI 'ui.open' @{ assetId = $assetId }
		$openedText = $openedUI.elements | Where-Object { $_.elementId -eq $elementId } | Select-Object -First 1
		Assert-That ($openedUI.dirty -eq $false -and $openedUI.canUndo -eq $false -and $openedText.text -eq 'Café PulseForge') 'MCP did not open the clean registered Runtime UI draft with the expected element.'
		$editedUI = Invoke-McpTool $runtimeUI 'ui.set_text' @{
			assetId = $assetId
			elementId = $elementId
			expectedRevision = $openedUI.revision
			text = 'MCP edited menu'
		}
		$editedText = $editedUI.elements | Where-Object { $_.elementId -eq $elementId } | Select-Object -First 1
		Assert-That ($editedUI.dirty -eq $true -and $editedUI.canUndo -eq $true -and $editedText.text -eq 'MCP edited menu') 'Runtime UI text edit did not update the authoritative draft and history.'
		$undoneUI = Invoke-McpTool $runtimeUI 'ui.undo' @{ assetId = $assetId; expectedRevision = $editedUI.revision }
		$undoneText = $undoneUI.elements | Where-Object { $_.elementId -eq $elementId } | Select-Object -First 1
		Assert-That ($undoneUI.changed -eq $true -and $undoneText.text -eq 'Café PulseForge' -and $undoneUI.dirty -eq $false) "Runtime UI Undo did not restore the saved text and clean savepoint: $($undoneUI | ConvertTo-Json -Compress -Depth 8)"
		$redoneUI = Invoke-McpTool $runtimeUI 'ui.redo' @{ assetId = $assetId; expectedRevision = $undoneUI.revision }
		$redoneText = $redoneUI.elements | Where-Object { $_.elementId -eq $elementId } | Select-Object -First 1
		Assert-That ($redoneUI.changed -eq $true -and $redoneText.text -eq 'MCP edited menu' -and $redoneUI.dirty -eq $true) 'Runtime UI Redo did not restore the edited text.'
		$savedUI = Invoke-McpTool $runtimeUI 'ui.save' @{ assetId = $assetId; expectedRevision = $redoneUI.revision }
		Assert-That ($savedUI.dirty -eq $false) 'Runtime UI save did not establish a clean savepoint.'
	}
	finally { Stop-McpSession $runtimeUI }

	$runtimeUIReopened = New-McpSession $runtimeUIProjectFile $runtimeUIRoot $userData $settings
	try {
		Start-McpSession $runtimeUIReopened
		$reopenedUI = Invoke-McpTool $runtimeUIReopened 'ui.open' @{ assetId = 'b0180000-0000-4000-8000-000000000030' }
		$reopenedText = $reopenedUI.elements | Where-Object { $_.elementId -eq 'b0180000-0000-4000-8000-000000000102' } | Select-Object -First 1
		Assert-That ($reopenedUI.dirty -eq $false -and $reopenedText.text -eq 'MCP edited menu') 'Saved Runtime UI text did not survive a fresh Editor process.'
	}
	finally { Stop-McpSession $runtimeUIReopened }

	Write-Output 'Private Editor MCP workflow passed: starter scene and Prefab authoring, stale revision rejection, fresh-process reopen, Runtime UI Undo/Redo, Signal Relay edit/save/reopen/play/export, and relocated execution of that MCP-published package.'
}
finally {
	if (Test-Path -LiteralPath $runRoot) {
		try { Remove-Item -LiteralPath $runRoot -Recurse -Force }
		catch { Write-Warning "Could not remove owned private workflow fixture '$runRoot': $($_.Exception.Message)" }
	}
}
