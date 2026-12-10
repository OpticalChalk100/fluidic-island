$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/common.hpp'
$content = Get-Content $path

# Fix the duplicate closing brace issue around line 183
$newContent = $content -replace 'float beatEnergy = 0\.0f;\r?\n\r?\n		// Video-frame accent color — dominant color from current video/cover art frame\r?\n		bool videoAccentAvailable = false;\r?\n		D2D1_COLOR_F videoAccentColor = D2D1::ColorF\(0\.35f, 0\.80f, 1\.00f, 1\.0f\);\r?\n};\r?\n};', '
	float beatEnergy = 0.0f;
	// Video-frame accent color — dominant color from current video/cover art frame
	bool videoAccentAvailable = false;
	D2D1_COLOR_F videoAccentColor = D2D1::ColorF(0.35f, 0.80f, 1.00f, 1.0f);
};'

$newContent | Set-Content $path
Write-Output 'Fixed duplicate brace in common.hpp'
