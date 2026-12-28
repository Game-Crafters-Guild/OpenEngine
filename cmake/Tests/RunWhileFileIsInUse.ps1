# RunWhileFileIsInUse.ps1 <file> <program> [arguments]: runs the program while this process holds the
# file open with no sharing, as the linker holds the library that it writes. Exits with the program's code.
$ErrorActionPreference = 'Stop' # An open that fails stops here, before the program runs.
$file = [IO.File]::Open($args[0], 'Open', 'ReadWrite', 'None')
$program = $args[1]
$arguments = @($args | Select-Object -Skip 2)
try { & $program @arguments } finally { $file.Close() }
exit $LASTEXITCODE
