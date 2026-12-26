# 🚫 请不要在任何公开平台宣传本软件

本软件不接受任何形式的公开宣传。若出现公开宣传、搬运或引流，仓库维护者可能随时归档或隐藏仓库，并删除已编译的发行版。

# Han1meViewer for Windows（C++ / WinUI 3）

🔞 **R18 警告：未满 18 岁禁止下载和使用。**

Han1meViewer-WinUI 顾名思义是一款使用 C++/WinRT 开发的 Windows 原生客户端，用于浏览、搜索、播放、下载和管理 Hanime1 相关公开视频页面内容。

本应用没有任何官方网站。GitHub Release 是唯一下载及更新渠道。

还请大家好好看片，不要去打击用爱发电的开发者们的积极性

## 构建并运行

```powershell
$msbuild = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\MSBuild.exe'
& $msbuild Han1meViewer.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
.\out\Release\Han1meViewer.exe
```

> 任何小朋友都能在五分钟内学会如何 [构建](docs/build.md)。

## 数据与隐私
- 数据默认位于 `%LOCALAPPDATA%\Han1meViewer\`（可用环境变量 `HANIME_DATA_DIR` 覆盖，便于测试/便携运行）。
- 保存内容：设置、Cookie（JSON，当前为应用本地明文存储）、本地观看记录、WebView2 用户数据。
- 不在日志中打印密码、Cookie 或媒体代理 token；本地代理只监听回环地址的随机端口并校验随机 token；媒体请求经代理携带站点所需的 Referer/Cookie。
- 本客户端不上传任何数据；登录可在应用内粘贴浏览器 Cookies（原始 Cookie 请求头，或 Cookie-Editor、EditThisCookie 导出的 JSON），或通过 WebView2 网页登录完成；Cloudflare 验证在 WebView2 中完成。

## 技术栈

| 层 | 选型 |
| --- | --- |
| 语言/UI | C++20 · C++/WinRT · WinUI 3（Windows App SDK 1.8，自包含未打包部署） |
| HTTP | libcurl 8.24.0（HTTP/2、TLS、重定向、Cookie、Range 流） |
| HTML/JSON | Lexbor（HTML5/CSS 选择器）· nlohmann/json 3.11.3 |
| 媒体 | libmpv（LGPL 构建，独立 mpv 播放窗口；C++ 封装的 mpv 客户端）+ 回环 `127.0.0.1` 随机 token 的本地代理 |
| 登录 | 应用内导入 Cookies（原始 Cookie 请求头或扩展 JSON 导出）；Microsoft.Web.WebView2（网页登录与 Cloudflare 验证） |
| 数据 | 本地 JSON 原子写入：设置、观看记录、Cookie、WebView2 数据 |

## 代码结构

```text
include/hanime/        独立后端接口：Models、Error、HttpClient、Parser、Service、MediaProxy
src/Services/          AppServices、ServiceInternals、HttpClient、SearchOptionsData.inc
src/Parsing/           Parser.cpp（Lexbor：首页/搜索/详情/评论/播放列表/账户等）
src/Playback/          MediaProxy.cpp（回环 Range 流、HLS 重写、URL 规范化）、MpvClient（libmpv C API 封装）
src/UI/                Ui 基础控件/主题；HomeSearch、VideoPage、MpvPlayerWindow、LibrarySettings、AuthDialogs
tests/                 离线测试：parser / service / store / media proxy
assets/                图标、Logo、内置 search_options JSON
third_party/           构建时还原的第三方源码与许可：lexbor-src、curl、nlohmann、libmpv（不入库）
MainWindow / App       WinUI 3 窗口、XAML/IDL 入口
scripts/               构建与测试脚本
```

后端（HTTP/解析/媒体/存储）不依赖 WinUI，可独立编译为控制台测试；UI 的耗时操作通过工作线程 + `ui_post` 回主线程，视图使用 `weak_ptr` 与请求代次防止旧回调访问已销毁控件。
