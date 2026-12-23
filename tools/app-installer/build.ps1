# The Windows program, with the compiler every Windows has: build.ps1 [OUT.exe]
param([string]$Out = "$PSScriptRoot\Note20 App Installer.exe")
$csc = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319\csc.exe"
& $csc /nologo /target:winexe /platform:x64 /optimize+ /warn:4 /out:$Out /r:System.IO.Compression.dll /r:System.IO.Compression.FileSystem.dll `
	/r:System.Windows.Forms.dll /r:System.Drawing.dll /r:System.Xml.dll "$PSScriptRoot\Phone.cs" "$PSScriptRoot\Ipa.cs" "$PSScriptRoot\Installer.cs" "$PSScriptRoot\Window.cs"
exit $LASTEXITCODE
