$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/common.hpp'
$content = Get-Content $path
# Remove the duplicate shelfFilterType line (the second occurrence)
$found = $false
$newContent = @()
foreach ($line in $content) {
    if ($line -eq '    int shelfFilterType = 0; // 0: All, 1: IMG, 2: Files') {
        if ($found) {
            continue  # Skip duplicate
        }
        $found = $true
    }
    $newContent += $line
}
$newContent | Set-Content $path
Write-Output 'Fixed duplicate shelfFilterType'