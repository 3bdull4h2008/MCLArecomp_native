$root = Resolve-Path (Join-Path $PSScriptRoot '../../../..')
$evidence = Join-Path $root 'build/deepseek_review/graphics_validation/codex-takeover'

foreach ($lane in 'vinyl', 'garage', 'world') {
    $log = Join-Path $evidence "$lane/opencode-free.log"
    $report = Join-Path $evidence "$lane/REPORT.md"
    if (Test-Path -LiteralPath $report) {
        "$lane - report written, review pending"
        continue
    }
    if (!(Test-Path -LiteralPath $log)) {
        "$lane - no local worker log"
        continue
    }
    $tail = Get-Content -LiteralPath $log -Tail 8
    if ($tail -match 'Free usage limit reached') {
        "$lane - free quota reached"
    } else {
        "$lane - completion unknown, check the worker session"
    }
}

foreach ($name in 'free-iceman-discriminators.md', 'free-vinyl-permutation.md', 'free-garage-world.md', 'REPORT.md') {
    $artifact = Get-Item -LiteralPath (Join-Path $evidence $name) -ErrorAction SilentlyContinue
    if ($artifact -and $artifact.Length -gt 0) {
        '{0} - {1:yyyy-MM-dd HH:mm:ss}' -f $artifact.Name, $artifact.LastWriteTime
    }
}

