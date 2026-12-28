use framework "Foundation"
use scripting additions

-- CPack supplies the mounted volume name. No Finder AppleEvents are needed.
on run argv
    set imageRoot to "/Volumes/" & item 1 of argv
    set backgroundPath to imageRoot & "/.background/background.tif"
    set imageURL to current application's NSURL's fileURLWithPath:backgroundPath
    -- NSURLBookmarkCreationMinimalBookmark | NSURLBookmarkCreationWithoutImplicitSecurityScope
    set options to (2 ^ 9) + (2 ^ 29)
    set bookmark to imageURL's bookmarkDataWithOptions:options includingResourceValuesForKeys:(missing value) relativeToURL:(missing value) |error|:(missing value)
    if bookmark is missing value then error "Cannot create DMG background bookmark"
    set encoded to (bookmark's base64EncodedStringWithOptions:0) as text
    set helper to "@CMAKE_CURRENT_SOURCE_DIR@/macx/dmg_layout.py"
    do shell script quoted form of "@DMG_PYTHON@" & " " & quoted form of helper & " " & quoted form of imageRoot & " " & quoted form of encoded
end run
