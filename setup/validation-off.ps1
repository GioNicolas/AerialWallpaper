# Removes the temporary measurement task (the CSVs in logs\validation are kept).
schtasks /delete /tn AerialWallpaperValidation /f 2>$null | Out-Null
'validation task removed'
