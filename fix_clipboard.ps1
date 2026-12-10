$path = 'C:\Users\arjit\Desktop\Projects\pulse-island\src/clipboard_shelf.cpp'
$content = Get-Content $path
$content = $content -replace 'shelf_\.push_back\(\{p, BaseName\(p\), IsImageExt\(p\), FileSize64\(p\}\)\)', 'shelf_.push_back({p, BaseName(p), static_cast<bool>(IsImageExt(p)), FileSize64(p)});'
$content = $content -replace 'shelf_\.insert\(shelf_\.begin\(\), \{p, BaseName\(p\), IsImageExt\(p\), FileSize64\(p\)\}\)', 'shelf_.insert(shelf_.begin(), {p, BaseName(p), static_cast<bool>(IsImageExt(p)), FileSize64(p)});'
$content | Set-Content $path
Write-Output 'Done fixing clipboard_shelf.cpp'