#requires -Version 7.2
[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [string] $Cli,
    [Parameter(Mandatory)]
    [string] $ScratchRoot,
    [ValidateSet('16', '128')]
    [int] $CapacityGiB = 16
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not $IsWindows) { throw 'This source-only demo requires Windows and PowerShell 7.2 or newer.' }

if (-not ('Storam.WorkspaceDemo.Native' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

namespace Storam.WorkspaceDemo {
    public static class Native {
        [StructLayout(LayoutKind.Sequential)]
        private struct SecurityAttributes {
            public uint Length;
            public IntPtr Descriptor;
            public int Inherit;
        }
        [StructLayout(LayoutKind.Sequential)]
        private struct ProcessMemory {
            public uint Size, PageFaults;
            public UIntPtr PeakWorkingSet, WorkingSet, PeakPaged, Paged,
                           PeakNonPaged, NonPaged, Pagefile, PeakPagefile;
        }
        [DllImport("advapi32.dll", EntryPoint="ConvertStringSecurityDescriptorToSecurityDescriptorW",
            ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern bool ConvertSddl(string sddl, uint revision, out IntPtr ptr, IntPtr length);
        [DllImport("kernel32.dll", EntryPoint="CreateDirectoryW",
            ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern bool CreateDirectory(string path, ref SecurityAttributes attrs);
        [DllImport("kernel32.dll", ExactSpelling=true)]
        private static extern IntPtr LocalFree(IntPtr pointer);
        [DllImport("kernel32.dll", EntryPoint="GetVolumePathNameW",
            ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern bool GetVolumePathName(string path, StringBuilder volume, uint length);
        [DllImport("kernel32.dll", EntryPoint="GetVolumeInformationW",
            ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern bool GetVolumeInformation(string root, IntPtr volumeName, uint volumeNameLength,
            IntPtr serial, IntPtr maxComponent, IntPtr flags, StringBuilder filesystem, uint filesystemLength);
        [DllImport("kernel32.dll", EntryPoint="GetDriveTypeW", ExactSpelling=true, CharSet=CharSet.Unicode)]
        private static extern uint GetDriveType(string root);
        [DllImport("kernel32.dll", EntryPoint="GetCompressedFileSizeW",
            ExactSpelling=true, CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern uint GetCompressedFileSize(string path, out uint high);
        [DllImport("kernel32.dll", ExactSpelling=true)]
        private static extern void SetLastError(uint code);
        [DllImport("psapi.dll", ExactSpelling=true, SetLastError=true)]
        private static extern bool GetProcessMemoryInfo(IntPtr process, ref ProcessMemory info, uint size);

        public static void RequireLocalFixedNtfs(string path) {
            var volume = new StringBuilder(32768);
            if (!GetVolumePathName(path, volume, (uint)volume.Capacity))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot find the scratch volume");
            var root = volume.ToString();
            if (GetDriveType(root) != 3)
                throw new InvalidOperationException("The scratch directory must be on a local fixed volume");
            var fs = new StringBuilder(64);
            if (!GetVolumeInformation(root, IntPtr.Zero, 0, IntPtr.Zero, IntPtr.Zero,
                                      IntPtr.Zero, fs, (uint)fs.Capacity))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot identify the scratch filesystem");
            if (!String.Equals(fs.ToString(), "NTFS", StringComparison.OrdinalIgnoreCase))
                throw new InvalidOperationException("The scratch directory must be on NTFS; the CLI can live elsewhere");
        }

        public static void CreatePrivateDirectory(string path, string ownerSid) {
            // Install the protected DACL at the same time as exclusive
            // creation; never open an existing directory and rewrite its ACL.
            string sddl = "O:" + ownerSid + "D:P(A;OICI;FA;;;" + ownerSid + ")(A;OICI;FA;;;SY)";
            IntPtr descriptor;
            if (!ConvertSddl(sddl, 1, out descriptor, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot build the private scratch ACL");
            try {
                var attrs = new SecurityAttributes {
                    Length = (uint)Marshal.SizeOf(typeof(SecurityAttributes)), Descriptor = descriptor
                };
                if (!CreateDirectory(path, ref attrs))
                    throw new Win32Exception(Marshal.GetLastWin32Error(), "Cannot exclusively create scratch directory");
            } finally { LocalFree(descriptor); }
        }

        public static ulong AllocatedFileBytes(string path) {
            uint upper;
            SetLastError(0);
            uint lower = GetCompressedFileSize(path, out upper);
            int err = Marshal.GetLastWin32Error();
            if (lower == UInt32.MaxValue && err != 0)
                throw new Win32Exception(err, "Cannot measure allocated backing bytes");
            return ((ulong)upper << 32) | lower;
        }

        public static ulong? PeakWorkingSetBytes(IntPtr process) {
            var counters = new ProcessMemory { Size = (uint)Marshal.SizeOf(typeof(ProcessMemory)) };
            return GetProcessMemoryInfo(process, ref counters, counters.Size)
                ? (ulong?)counters.PeakWorkingSet.ToUInt64() : null;
        }
    }
}
'@
}

function Get-PlainLocalPath([string] $Path, [bool] $Directory) {
    # Reject dev paths, share paths, drive-relative paths, ADS and ambiguous
    # Windows components before full-path normalization can hide them.
    if ($Path -notmatch '^[A-Za-z]:[\\/]') { throw 'Use an explicit drive-rooted local Windows path.' }
    $pieces = @($Path.Substring(3) -split '[\\/]' | Where-Object { $_ -ne '' })
    foreach ($part in $pieces) {
        if ($part -match '^(?:\.|\.\.)$|[ .]$|[:*?"<>|\x00-\x1F]' -or
            $part -match '^(?:CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|COM[1-9¹²³]|LPT[1-9¹²³])(?:\.|$)') {
            throw 'Ambiguous, reserved, or traversing Windows path component.'
        }
    }
    $full = [IO.Path]::GetFullPath($Path)
    if ($pieces.Count -eq 0) { throw 'Do not use a drive root as a scratch parent or executable.' }
    $current = [IO.Path]::GetPathRoot($full)
    for ($i = 0; $i -lt $pieces.Count; ++$i) {
        $current = Join-Path $current $pieces[$i]
        $item = Get-Item -LiteralPath $current -Force
        if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw "Reparse points are not allowed: $current"
        }
        $wantDirectory = $Directory -or $i -lt ($pieces.Count - 1)
        if ($item.PSIsContainer -ne $wantDirectory) { throw "Unexpected path type: $current" }
    }
    return $current
}

function Assert-PrivateParent([string] $Path, [string] $Owner) {
    $acl = Get-Acl -LiteralPath $Path
    $sidType = [Security.Principal.SecurityIdentifier]
    if ($acl.GetOwner($sidType).Value -ne $Owner) {
        throw 'The explicit NTFS scratch parent must be owned by the current user.'
    }
    # Fail closed on broad mutation permissions instead of attempting to
    # calculate effective rights across deny ACEs. System/admin are trusted.
    $trusted = @($Owner, 'S-1-5-18', 'S-1-5-32-544')
    $mutation = [long]0x500D0156
    foreach ($rule in $acl.GetAccessRules($true, $true, $sidType)) {
        if ($rule.AccessControlType -eq [Security.AccessControl.AccessControlType]::Allow -and
            ($rule.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly) -eq 0 -and
            $rule.IdentityReference.Value -notin $trusted -and
            (([long]$rule.FileSystemRights -band $mutation) -ne 0)) {
            throw 'The scratch parent grants mutation to another principal; choose a private folder.'
        }
    }
}

function Remove-OwnedFixture([string] $Path, [string] $ParentPath, [string] $LeafName) {
    $directory = Get-Item -LiteralPath $Path -Force
    if ($directory.FullName -ne $Path -or $directory.Parent.FullName -ne $ParentPath -or
        $directory.Name -ne $LeafName -or -not $directory.PSIsContainer -or
        ($directory.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Refusing cleanup of an unexpected directory: $Path"
    }
    $names = @('workspace.stor', 'input.bin')
    # Inspect every entry before deleting either known file. On any exception,
    # retain the complete fixture, including any recovery sidecar.
    $entries = @(Get-ChildItem -LiteralPath $Path -Force)
    foreach ($entry in $entries) {
        if ($entry.Name -cnotin $names -or $entry.PSIsContainer -or
            $entry.DirectoryName -ne $Path -or
            ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Retaining scratch with unknown or non-plain files: $Path"
        }
    }
    try {
        foreach ($entry in $entries) { [IO.File]::Delete($entry.FullName) }
        [IO.Directory]::Delete($Path, $false)
    } catch {
        throw "Cleanup did not complete; some known files may already have been removed. Scratch path: $Path. $($_.Exception.Message)"
    }
}

$cliPath = Get-PlainLocalPath $Cli $false
if ([IO.Path]::GetExtension($cliPath) -ine '.exe') { throw 'Pass the full path of the built storam-paged.exe.' }
$parent = Get-PlainLocalPath $ScratchRoot $true
[Storam.WorkspaceDemo.Native]::RequireLocalFixedNtfs($parent)
$owner = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
Assert-PrivateParent $parent $owner
$freeBytes = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($parent)).AvailableFreeSpace
if ($freeBytes -lt 128MB) { throw 'The demo requires at least 128 MiB available on the scratch volume.' }
$leaf = 'storam-paged-demo-' + [guid]::NewGuid().ToString('N')
$runPath = Join-Path $parent $leaf
$workspace = Join-Path $runPath 'workspace.stor'
$inputPath = Join-Path $runPath 'input.bin'
$exeSha = (Get-FileHash -LiteralPath $cliPath -Algorithm SHA256).Hash
$steps = [Collections.Generic.List[object]]::new()
$observations = [Collections.Generic.List[object]]::new()
$safety = @{ child_stopped = $true; cleanup_allowed = $true }

function Invoke-DemoStep([string] $Label, [string[]] $CliArguments) {
    $start = [Diagnostics.ProcessStartInfo]::new($cliPath)
    $start.WorkingDirectory = $runPath
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true
    $start.RedirectStandardError = $true
    foreach ($item in $CliArguments) { $start.ArgumentList.Add($item) }
    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $start
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $started = $false
    try {
        if (-not $process.Start()) { throw "Could not launch '$Label'." }
        $started = $true
        $safety.child_stopped = $false
        $handle = $process.Handle
        $stdout = $process.StandardOutput.ReadToEndAsync()
        $stderr = $process.StandardError.ReadToEndAsync()
        if (-not $process.WaitForExit(30000)) {
            # The child is ours. Do not retry a possibly committed write.
            throw "Timed out at '$Label'; outcome unknown. Do not retry it automatically."
        }
        $watch.Stop()
        $peak = [Storam.WorkspaceDemo.Native]::PeakWorkingSetBytes($handle)
        # A different descendant could inherit the redirected pipe even after
        # the launched child exits. Bound the drain; never kill descendants.
        $drain = [Threading.Tasks.Task]::WhenAll([Threading.Tasks.Task[]]@($stdout, $stderr))
        $safety.cleanup_allowed = $false
        if (-not $drain.Wait(5000)) {
            throw "Redirected streams did not close after '$Label'; retaining the private fixture."
        }
        $safety.cleanup_allowed = $true
        $out = $stdout.GetAwaiter().GetResult()
        $err = $stderr.GetAwaiter().GetResult()
        $steps.Add([ordered]@{
            step = $Label
            child_pid = $process.Id
            exit_code = $process.ExitCode
            wall_elapsed_ms = [math]::Round($watch.Elapsed.TotalMilliseconds, 3)
            child_peak_working_set_bytes = $peak
        })
        if ($process.ExitCode -ne 0 -or $err -ne '') {
            throw "Storam command '$Label' failed (exit $($process.ExitCode)): $err"
        }
        return ($out | ConvertFrom-Json -ErrorAction Stop)
    } finally {
        try {
            if ($started) {
                if (-not $process.HasExited) {
                    try { $process.Kill() }
                    catch [InvalidOperationException] { if (-not $process.HasExited) { throw } }
                }
                $safety.child_stopped = $process.WaitForExit(5000)
                if (-not $safety.child_stopped) { throw "Owned child did not stop: '$Label'." }
            }
        } finally { $process.Dispose() }
    }
}

function Measure-Backing([string] $Label) {
    $allocated = [Storam.WorkspaceDemo.Native]::AllocatedFileBytes($workspace)
    if ($allocated -gt 8MB) { throw "Backing allocation exceeded the 8 MiB demonstration limit at '$Label'." }
    $observations.Add([ordered]@{ sample = $Label; backing_allocated_bytes = $allocated })
    return $allocated
}

# Fail if even this randomly generated URI already exists. CreateDirectoryW
# also enforces exclusive creation independent of the preliminary observation.
if (Test-Path -LiteralPath $runPath) { throw "Run directory already exists: $runPath" }
$owned = $false
$completed = $false
try {
    [Storam.WorkspaceDemo.Native]::CreatePrivateDirectory($runPath, $owner)
    $owned = $true
    $init = Invoke-DemoStep 'init' @('init', $workspace, '--capacity-gib', [string]$CapacityGiB)
    $logical = [long]$CapacityGiB * 1GB
    if ($init.schema -cne 'storam-paged-init-v1' -or $init.logical_bytes -ne $logical -or
        $init.committed_generation -ne 0 -or $init.page_cache_budget_bytes -ne 4MB -or
        -not $init.reopen_verified -or $init.windows_ram_added) {
        throw 'Unexpected initialization metadata.'
    }
    $initialAllocated = Measure-Backing 'after init'
    if ($init.backing_allocated_bytes -ne $initialAllocated) {
        throw 'Independent initialized backing allocation does not match CLI metadata.'
    }

    $marks = @(
        [ordered]@{ offset = [long]0; value = [byte]0x41; hex = '41' }
        [ordered]@{ offset = [long]4GB; value = [byte]0x42; hex = '42' }
        [ordered]@{ offset = [long]8GB; value = [byte]0x43; hex = '43' }
        [ordered]@{ offset = $logical - 1; value = [byte]0x5a; hex = '5a' }
    )
    $generation = 0
    foreach ($mark in $marks) {
        [IO.File]::WriteAllBytes($inputPath, [byte[]]@($mark.value))
        ++$generation
        $write = Invoke-DemoStep "write marker at $($mark.offset)" @(
            'write-file', $workspace, '--offset', [string]$mark.offset, '--input', $inputPath)
        if ($write.schema -cne 'storam-paged-write-file-v1' -or $write.offset -ne $mark.offset -or
            $write.bytes -ne 1 -or $write.generation -ne $generation) { throw 'Marker write receipt mismatch.' }
        $null = Measure-Backing "after marker $generation"
    }

    $bulkOffset = 8MB - 1
    [byte[]]$bulk = [Text.Encoding]::ASCII.GetBytes(('aZ' * 524288))
    $payloadHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bulk))
    [IO.File]::WriteAllBytes($inputPath, $bulk)
    $write = Invoke-DemoStep 'write unaligned 1 MiB' @(
        'write-file', $workspace, '--offset', [string]$bulkOffset, '--input', $inputPath)
    if ($write.schema -cne 'storam-paged-write-file-v1' -or $write.offset -ne $bulkOffset -or
        $write.bytes -ne 1MB -or $write.generation -ne 5) { throw 'Bulk write receipt mismatch.' }
    $finalAllocated = Measure-Backing 'after bulk write'
    $verify = Invoke-DemoStep 'verify unaligned 1 MiB in fresh process' @(
        'verify-file', $workspace, '--offset', [string]$bulkOffset, '--input', $inputPath)
    if ($verify.schema -cne 'storam-paged-verify-file-v1' -or $verify.offset -ne $bulkOffset -or
        $verify.bytes -ne 1MB -or $verify.generation -ne 5 -or -not $verify.match) {
        throw 'Fresh-process bulk verification mismatch.'
    }
    if ((Get-FileHash -LiteralPath $inputPath -Algorithm SHA256).Hash -ne $payloadHash) {
        throw 'Unexpected change to independent bulk input.'
    }
    # Verify every marker after *all* writes; this catches 32-bit aliasing.
    foreach ($mark in $marks) {
        $read = Invoke-DemoStep "read marker at $($mark.offset) in fresh process" @(
            'read', $workspace, '--offset', [string]$mark.offset, '--count', '1')
        if ($read.schema -cne 'storam-paged-read-v1' -or $read.offset -ne $mark.offset -or
            $read.bytes -ne 1 -or $read.generation -ne 5 -or $read.hex -cne $mark.hex) {
            throw "64-bit marker mismatch at offset $($mark.offset)."
        }
    }
    $hole = Invoke-DemoStep 'read unwritten gap' @('read', $workspace, '--offset', '1048576', '--count', '2')
    if ($hole.schema -cne 'storam-paged-read-v1' -or $hole.offset -ne 1048576 -or
        $hole.bytes -ne 2 -or $hole.generation -ne 5 -or $hole.hex -cne '0000') {
        throw 'Unwritten gap was not zero.'
    }
    $completed = $true
} finally {
    if ($owned -and (-not $safety.child_stopped -or -not $safety.cleanup_allowed)) {
        Write-Warning "Retaining scratch because the owned child or its redirected streams did not stop cleanly: $runPath"
    } elseif ($owned) {
        try { Remove-OwnedFixture $runPath $parent $leaf }
        catch {
            if ($completed) { throw }
            Write-Warning "Scratch was not cleaned because it was not safe: $runPath. $($_.Exception.Message)"
        }
    }
}

[ordered]@{
    schema = 'storam-paged-windows-demo-v1'
    cli_sha256 = $exeSha
    filesystem = 'NTFS'
    logical_bytes = $logical
    committed_payload_bytes = 1MB + 4
    final_committed_generation = 5
    payload_sha256 = $payloadHash
    page_cache_budget_bytes = $init.page_cache_budget_bytes
    page_cache_peak_bytes = $null
    final_backing_allocated_bytes = $finalAllocated
    allocation_samples = $observations.ToArray()
    windows_ram_added = $false
    scratch_removed = $true
    child_commands = $steps.ToArray()
} | ConvertTo-Json -Depth 5
