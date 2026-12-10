$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/common.hpp'
$content = Get-Content $path

# Find line 183 (index 182) which has the duplicate };
# We want to remove line 183 (the extra }); on line 183)
$newContent = $content | Where-Object { $_.Trim() -ne '};' }

# But we only want to remove one instance. Let's find the line index of the duplicate
for ($i = 0; $i -lt $content.Count; $i++) {
    if ($content[$i].Trim() -eq '};' -and $content[$i+1].Trim() -eq '};') {
        Write-Output "Found duplicate }; at line $($i+2)"
        $content[$i] = ''  # blank out the duplicate
        break
    }
}

$content | Set-Content $path
Write-Output 'Fixed duplicate brace'
