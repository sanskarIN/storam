# Experimental Windows 16 GiB region demo

The optional `region16` executable exposes exactly 17,179,869,184 bytes of
logical, storage-backed address space to this CLI. It does **not** add physical
RAM, extend Windows system memory, or accelerate existing applications. The
existing bounded FileStore library is unchanged. Use a normal, non-elevated
PowerShell and keep this demo away from real data.

## Build from source (MinGW-w64)

Use 64-bit Windows, a C++23-capable MinGW-w64 toolchain, and CMake 3.20 or
newer. Make the MinGW compiler, make program and runtime DLL directory
available on PATH. From the extracted sources:

```powershell
cmake -S . -B build/demo -G 'MinGW Makefiles' -DCMAKE_BUILD_TYPE=Release -DSTORAM_BUILD_REGION16_DEMO=ON
cmake --build build/demo --parallel 1
ctest --test-dir build/demo --output-on-failure
$demo = (Resolve-Path build/demo/region16.exe).Path
```

The demo is off by default, requires native Windows, and links Windows CNG
(`bcrypt`). Source downloads do not include executables or compiler runtime
DLLs. If you build with another supported Windows generator, the executable
location may differ; Visual Studio/MSVC was not qualified for this preview.

## Try sparse addresses without filling the drive

Choose a fresh plain directory on your local fixed or removable drive, owned
and controlled by you. Do not use a network share, untrusted folder, or
symlink/junction path. The example writes a few bytes in disposable files.

```powershell
$dir = New-Item -ItemType Directory -Path (
    Join-Path 'E:\' ("storam-preview-" + [guid]::NewGuid().ToString("N")))
$manifest = Join-Path $dir.FullName 'scratch.region'
$regionId = '714162'
& $demo create $manifest $regionId
& $demo set $manifest $regionId 0 1234abcd
& $demo set $manifest $regionId 8589934592 89abcdef
& $demo read $manifest $regionId 0 4
& $demo read $manifest $regionId 8589934592 4
& $demo read $manifest $regionId 17179869183 1
```

The three reads should print `1234abcd`, `89abcdef`, and `00`. On each
startup the CLI reopens the same region files. The ID must match the one
supplied at creation; it is not a password or an authentication mechanism.
Keep the manifest and its sibling segment files together until you finish.
Once done, remove only the disposable folder you created.


### Export more than 8 MiB to one file

Use `export-range` with a decimal byte offset and count (1 byte through the
end of the region). The existing `export` command retains its 8 MiB bound.

```powershell
# Save 32 MiB from offset zero as a new, ordinary binary file.
& $demo export-range $manifest $regionId 0 33554432 (Join-Path $dir.FullName 'snapshot.bin')
```

The command reads one manifest, verifies each referenced pack it touches once,
and writes unwritten bytes as zeros. It uses a reusable slice no larger than
one 8 MiB segment, plus at most one encoded pack in memory. The **destination**
needs enough space for the ordinary output file and the free-space reserve;
an exported hole still uses output disk space. Export writes a sibling
`.staging` file first and publishes only after the complete output is flushed.
It never replaces an existing destination or staging file. A normal failure
such as a corrupt late pack leaves no final output; a process interruption can
leave the private staging file. Follow the same private-directory and
single-command rules as other operations. This does not add system RAM or make
the ordinary binary file a new Storam region.

## Boundaries and limitations

- Up to 64 bytes per `set` or hex `read` and 8 MiB per file `import` or
  `export`. Unwritten bytes read as zero. The optional development tests leave
  a small disposable fixture under the build directory for inspection.
- No full 16 GiB is preallocated. Segment generations are retained, including
  after a region is cleared, so real disk usage can grow with repeated writes.
  Disk admission is conservative and requires at least a 64 MiB free-space
  reserve, plus staging capacity; it does not reserve space for later calls.
- Assume one command at a time, no other readers/writers and no external file
  edits. Do not delete or edit lock, staging, manifest, or pack files to force
  recovery. Failed native I/O or a crash may require discarding the fixture.
  New writer markers are released by the OS when the owning process exits.
  Later writes skip occupied segment-generation names, including abandoned
  pack staging files. Manifest updates also skip occupied update staging
  names, up to 64 slots. Existing stages are neither adopted nor deleted.
  Legacy writer markers, a legacy manifest .staging file, or an exhausted
  staging window still fail closed. A later successful write does not commit
  the interrupted write. This is not recovery from incomplete disk writes.
- SHA-256 record checks are for corruption detection, not malicious tampering
  or rollback protection. There is no crash/power-loss, dense-capacity, or
  production-data qualification for this preview.
