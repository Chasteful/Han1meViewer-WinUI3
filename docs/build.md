### 构建工具与环境配置

* **系统要求**：Windows 10 2004（19041）及以上，x64。
* **编译器与 SDK**：**Visual Studio 2022 Build Tools**（或 VS 2022），需包含 MSVC v143、Windows SDK **10.0.26100** 及 **C++ (v143) Universal Windows Platform tools**（XAML 编译器依赖）。`MSBuild.exe` 默认路径通常为 `C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe`。
* **构建工具链**：CMake（仅首次编译 Lexbor 静态库时需要）、NuGet、`curl.exe`、`tar.exe`（Windows 10 1803+ 自带）以及 MSVC `lib.exe`（用于从官方 libcurl 导出生成 x64 导入库）。
* **第三方依赖**：Lexbor 3.0.1、libcurl 8.24.0（原版官方构建）、nlohmann/json 3.11.3 与 MediaInfo 26.12（官方 `MediaInfo_DLL` x64 运行时，用于播放统计中的媒体技术信息）不纳入 Git，首次构建时会自动下载、校验并还原至 `third_party\`；其余包由 NuGet 还原。

### 首次准备

推荐直接运行 `scripts\build.ps1`，它会依次完成第三方依赖还原、Lexbor 静态库编译、NuGet 还原、MSBuild 构建与 CRT 复制。直接使用 MSBuild 时也会自动触发 `RestoreThirdPartyDependencies`。

若需手动准备或提前缓存依赖（支持离线复用已有文件或下载缓存）：

```powershell
# 可选：手动还原全部第三方依赖（不指定 -Dependency 时默认还原全部）
.\scripts\fetch-dependencies.ps1

# 可选：绕过 GH 代理，直接使用官方地址（默认代理失败时也会回退到官方地址）
.\scripts\fetch-dependencies.ps1 -Mirror ''

```

手动编译 Lexbor 静态库并还原 NuGet 包：

```powershell
cmake -S third_party/lexbor-src -B build/lexbor -G "Visual Studio 17 2022" -A x64 `
  -DLEXBOR_BUILD_STATIC=ON -DLEXBOR_BUILD_SHARED=OFF `
  -DLEXBOR_BUILD_TESTS=OFF -DLEXBOR_BUILD_EXAMPLES=OFF -DLEXBOR_BUILD_UTILS=OFF
cmake --build build/lexbor --config Release --target lexbor_static

# 如尚未还原，手动还原 NuGet 包
& $msbuild Han1meViewer.vcxproj /t:Restore /p:Configuration=Release /p:Platform=x64 /nologo

```

> **缓存与校验**：已完整还原的依赖不会重复下载；压缩包与校验记录缓存在已忽略的 `build\dependencies\` 中。首次下载需要联网；如需自定义镜像，可传入支持完整上游 URL 的 HTTPS 镜像（如 `-p:DependenciesMirror=[https://mirror.example/](https://mirror.example/){url}`）。所有下载均校验固定的 SHA-256，校验失败不会安装到 `third_party\`。

### 构建与运行

```powershell
$msbuild = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
& $msbuild Han1meViewer.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
.\out\Release\Han1meViewer.exe

```

* **Release 产物**：位于 `out\Release\`，已包含 Windows App SDK 自包含运行文件、`libcurl-x64.dll`、`MediaInfo.dll` 与本地 VC++ 运行库 DLL，可整体复制到干净的 x64 Windows 10/11 环境运行。
* **Debug 配置**：中间文件位于 `build\obj\Debug`（未预置产物），可按需使用相同命令切换配置构建。

### 测试

测试逻辑全部用 Python 编写，位于 `tests\python\`。为了仍然验证真实的 C++ 实现，`tests\native\` 提供一层测试桥接代码，编译为 `build\test_bridge\hanime_test_bridge.dll`；Python 通过该 DLL 调用生产代码。运行 `scripts\test.ps1` 时，只有 `include\`、`src\` 或 `tests\native\` 下的文件变化才会增量重编译对应的 C++ 文件，修改或新增 Python 测试本身不会触发 C++ 编译。测试均在离线/本地回环环境下运行，无需真实账号或外网连接：

```powershell
.\scripts\test.ps1                            # 全部 52 项测试
.\scripts\test.ps1 parser                     # 仅解析器测试（可换 media_proxy / service / store）
.\scripts\test.ps1 parser -k video            # 按测试名过滤
python tests\python\run_tests.py              # DLL 已构建时直接运行 Python 测试
```
