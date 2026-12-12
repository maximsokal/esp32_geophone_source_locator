# Console code pages are shared with attached native tools. Capture them
# before entering the wrapper's try/finally, even when PowerShell has pipes.
function Get-ToolEncoding {
    @{
        Input = [Console]::InputEncoding
        Output = [Console]::OutputEncoding
        Pipeline = $OutputEncoding
        PythonUtf8 = $env:PYTHONUTF8
        PythonIoEncoding = $env:PYTHONIOENCODING
    }
}

# Dot-source these functions so $OutputEncoding is set in the wrapper scope.
function Set-ToolUtf8 {
    $utf8 = [Text.UTF8Encoding]::new($false)
    # CMake 3.30 execute_process(AUTO) uses the console input code page.
    [Console]::InputEncoding = $utf8
    # PowerShell uses the output code page when reading a native pipe.
    [Console]::OutputEncoding = $utf8
    $OutputEncoding = $utf8
    $env:PYTHONUTF8 = "1"
    $env:PYTHONIOENCODING = "utf-8"
}

function Restore-ToolEncoding([hashtable]$Previous) {
    $env:PYTHONUTF8 = $Previous.PythonUtf8
    $env:PYTHONIOENCODING = $Previous.PythonIoEncoding
    $OutputEncoding = $Previous.Pipeline
    [Console]::InputEncoding = $Previous.Input
    [Console]::OutputEncoding = $Previous.Output
}

function Exit-ToolFailure([int]$Code, [string]$Message) {
    [Console]::Error.WriteLine($Message)
    exit $Code
}
