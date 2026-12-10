$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/common.hpp'
$content = Get-Content $path

$insertAt = -1
for ($i = 0; $i -lt $content.Count; $i++) {
    if ($content[$i] -match 'float beatEnergy = 0\.0f;') {
        $insertAt = $i + 1
        break
    }
}

if ($insertAt -eq -1) {
    Write-Output 'Could not find target line'
    exit 1
}

$newLines = @(
    '',
    '	// Video-frame accent color — dominant color from current video/cover art frame',
    '	bool videoAccentAvailable = false;',
    '	D2D1_COLOR_F videoAccentColor = D2D1::ColorF(0.35f, 0.80f, 1.00f, 1.0f);',
    '};'
)

$top = $content | Select-Object -First $insertAt
$bottom = $content | Select-Object -Skip $insertAt
$newContent = $top + $newLines + $bottom
$newContent | Set-Content $path
Write-Output 'Done inserting videoAccent fields into common.hpp'
