$msbuild = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
& $msbuild Han1meViewer.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
.\out\Release\Han1meViewer.exe