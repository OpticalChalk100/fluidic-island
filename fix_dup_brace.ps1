$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/common.hpp'
$content = Get-Content $path

$dupIdx = -1
for ($i = 0; $i -lt $content.Count; $i++) {
    if ($content[$i].Trim() -eq '};') {
        if ($content[$i+1] -and $content[$i+1].Trim() -eq '};') {
            $dupIdx = $i
            break
        }
    }
}

if ($dupIdx -eq -1) {
    Write-Output 'Could not find duplicate };'
    exit 1
}

$content[$dupIdx] = ''
$content | Set-Content $path
Write-Output 'Removed duplicate }; at line ' + ($dupIdx + 1)
