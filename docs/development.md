# 内核开发

## 手动编译和调试

在 Windows x64 上准备 Python 3.14、Visual Studio 2022（C++ 桌面开发和 Windows SDK）以及 CMake 3.20 或更高版本。在源码根目录打开 PowerShell。

```powershell
python -m venv .venv
$py = ".\.venv\Scripts\python.exe"
& $py -m pip install -r requirements.txt
cmake -S engine -B engine/build -A x64
cmake --build engine/build --config Release --parallel 2
```

播放器会生成在根目录。把下面的游戏路径换成自己的 3.3 桌面版目录，里面应有 `launch.swf`、`assets` 和 `Adobe AIR`。

```powershell
$game = "D:\Games\BVN-3.3"
& $py compiler/bvncc.py document $game -o .\out\3.3 --jobs 2
.\BVN.exe --document .\out\3.3
```

之后启动只用最后一行。只改 C++ 或 HLSL 时重新构建播放器即可。手动编译不同的资源版本时，给每份指定单独的输出目录，方便对比。想在同一份成品里增量更新人物，用[便携版](../tools/portable/使用说明.md)重新选择原目录。

看一份人物带了哪些类和脚本，或单独编译它，可以用 [inspect 和 compile](modding.md#1-查看并编译一个-swf)。在 PowerShell 里打开帧统计，可以分别看到脚本、绘制和提交耗时。

```powershell
$env:BVN_HOST_PROFILE = "1"
try {
    .\BVN.exe --document .\out\3.3 | Tee-Object .\out\frames.log
} finally {
    Remove-Item Env:BVN_HOST_PROFILE -ErrorAction SilentlyContinue
}
```

调试时可用 `BVN_SETTINGS_PATH` 指向单独的存档副本，避免改动常用配置。设置 `BVN_HOST_CAPTURE_DIR` 为已有的目录，可以保存前 840 帧内的定期截图。两项都支持中文和空格。

```powershell
$debugDir = New-Item -ItemType Directory -Force -Path ".\out\调试记录"
$env:BVN_SETTINGS_PATH = Join-Path $debugDir.FullName "调试存档.sav"
$env:BVN_HOST_CAPTURE_DIR = $debugDir.FullName
try {
    .\BVN.exe --document .\out\3.3 | Out-Host
} finally {
    Remove-Item Env:BVN_SETTINGS_PATH, Env:BVN_HOST_CAPTURE_DIR -ErrorAction SilentlyContinue
}
```

## 源码结构

运行本地人物库时，程序需要找到对应的 `data` 和 `reference`。在游戏资源目录启动，或让可执行文件与这些目录放在一起。使用 `--document` 时直接指定已生成的应用目录。

| 工作 | 建议从这里阅读 |
| --- | --- |
| 解析 SWF 和 ABC | [compiler/assets](../compiler/assets/) 与 [compiler/avm2](../compiler/avm2/) |
| 原生代码生成 | [llvm_codegen.py](../compiler/avm2/llvm_codegen.py) 与 [aot_build.py](../compiler/avm2/aot_build.py) |
| 数据准备与导入 | [compiler/prepare](../compiler/prepare/) 与 [compiler/mods](../compiler/mods/) |
| AS3 对象和调用 | [engine/runtime](../engine/runtime/) |
| 程序入口、游戏和改版交互 | [host_main.cpp](../engine/host/host_main.cpp)、[game](../engine/host/game/)、[mods](../engine/host/mods/) |
| 显示列表、绘图和渲染 | [display](../engine/host/display/)、[drawing](../engine/host/drawing/)、[render](../engine/host/render/) |
| Flash API、事件、网络和媒体 | [flash](../engine/host/flash/)、[events](../engine/host/events/)、[io](../engine/host/io/)、[media](../engine/host/media/) |

着色器位于 [render/shaders](../engine/host/render/shaders/)。构建时会将编译结果嵌入程序，修改 HLSL 后重新构建即可。修改跨模块 C++ 类的布局或更换工具链时，建议使用新构建目录。

## 本地资源

| 路径 | 内容 |
| --- | --- |
| `reference/swf_output_344/` | 本地原始文档和关联资源 |
| `data/aot/`、`data/gfxpack/` | 与本地 SWF 一致的编译产物、贴图和时间轴索引 |
| `data/aot/embedded/registry.json` | 原始文档的内嵌模块登记表 |
| `data/mod_cache/` | 导入后的资源清单和按内容复用的对象、图形包 |
| `data/mod_cache/library.txt` | 合并人物库标识 |
| `data/user/` | 玩家配置和保存数据 |
| `%LOCALAPPDATA%/BVN/` | 可重新生成的图集镜像与已解压 SWF 缓存 |

源码包可独立编译。用自备的主文档和配套素材[首次生成基础资源](modding.md)，再启动游戏或导入改版。`bvncc.py prepare` 会把内嵌 SWF 解到 `data/cache/embedded/`，按内容去重，在独立目录完成编译与校验后生成 `data/`。原始文件的摘要决定加载哪个模块，替换改版文件后要重新导入。跨卷安装时，图集镜像最多占用 2 GiB，SWF 缓存最多占用 1 GiB。设置环境变量 `BVN_NO_LOCAL_CACHE=1` 可关闭本机缓存。

## 贴图预处理与绘制

导入时，`bvn_pack_textures` 将尺寸和 RGBA 完全一致的图块共用一份存储。它在原图集旁的 `coverage/` 目录生成同名 `.bvc`。每个图块有 16 × 16 格的可见区域和不透明区域记录，采样边界多检查一圈纹素。旧图集可单独补索引。以下命令以已有的 `effect.bvt` 为例，多个图集 ID 用空格分隔。

```powershell
.\engine\build\Release\bvn_pack_textures.exe --coverage effect
```

程序核对图集来源、区域表、页面表和索引校验值。索引缺失、损坏或与图集不符时走完整贴图路径。原始 SWF、AS3 的对象身份、坐标和 `BitmapData` 的可读像素保持独立。

- **加载**　后台读取图集。大包优先准备密集图页，用真实播放位置预测接下来的 32 帧。同一图形包、电影、时间轴和播放位置共用本轮扫描。预测不会推进人物状态，跳帧后按新位置重算。资源没准备好时仍按当前帧的实际请求读取。
- **传输**　按非透明范围重新排布 GPU 图页，保留采样边缘。只有占用至少减少约六分之一才使用紧凑图页。透明边缘被颜色偏移等操作显露时，从已有图页恢复完整范围，必要时回退到原图。少量滤镜图块保留原始 RGBA，与整页共用 96 MiB 的 CPU 缓存。
- **可见性**　先按舞台与裁剪窗口排除不可见区域。仅用已驻留、能证明完全不透明的普通贴图建立 64 × 48 格的遮挡表。对有大块空白的图像，按预计节省的面积决定是否拆分。旋转、投影、遮罩和可能显露透明像素的变换保留保守路径。离屏 `BitmapData.draw` 仍按目标位图计算。
- **提交**　D3D11 实例缓冲保存四边形、纹理坐标、深度和颜色变换。相邻且渲染状态相容的图块可合批。保留原绘制顺序，需要读取背景颜色的混合模式逐项合成。

调试时，将以下环境变量设为 `1` 可单独检查各项优化的影响。

| 变量 | 用途 |
| --- | --- |
| `BVN_NO_COVERAGE` | 禁用覆盖索引、紧凑图页和对应的可见性优化 |
| `BVN_NO_COMPACT` | 仅禁用紧凑图页 |
| `BVN_NO_ADAPTIVE_WARMUP` | 用原有整包预读预算对照按密度预读 |
| `BVN_NO_EARLY_IMAGES` | 停用头像提前解码与上传 |
| `BVN_NO_FILTER_CELLS` | 停用小滤镜图块缓存 |
| `BVN_ATLAS_USAGE`、`BVN_TIMELINE_TRACE` | 记录用到的图页、预测和后台任务。详细日志会影响计时 |

### 动态位图与滤镜复用

脚本创建的纯色 `BitmapData` 复用 1 × 1 的只读底图，每个线程最多保存 32 种颜色。AS3 对象、尺寸、透明度和释放状态各自独立。写入时走原有的写时复制流程。全透明填充不分配图层。

同一显示列表内的发光、模糊和阴影可以复用已算好的结果。128 个弱引用按每组 4 个候选组织，避免不同颜色交错时连续覆盖同一个条目。候选索引只缩小比较范围，实际复用还要逐层核对输入、滤镜链、采样、色彩矩阵、遮罩、裁剪与变换。整数平移可以共用结果，亚像素相位不同会重新计算。动态置换图会按原语义读取当前像素。

## 内存与事件

显示列表在帧边界跟踪脚本、舞台、离场时钟、定时器、异步任务和原生持有的引用。战斗中按批清理不可达节点，并只释放整页都不可达的对象、数组和闭包存储。弱字典中的对象在这一阶段仍受保护。回到安全菜单后才做完整回收。临时保留离场对象的原生调用者必须传入持有的根引用。

事件停止传播和取消默认行为的标记由运行时维护，脚本写入同名动态属性不会影响分发。框架扩展同样使用宿主私有存储。方法转发保留原方法的参数数量、可选参数和参数错误处理。

## 接口约束

保持人物可见的类名、命名空间、参数、返回值及事件顺序。播放器偏好只挂接主文档，原方法由本机宿主持有。显示列表仍引用的时间轴、计时器回调、监听器、异步加载和临时离场对象都需要纳入生命周期测试。请在修改原生缓存或 AS3 调度后同时验证原始配置和正式版配置。

## 分析引导优化

如需生成按本机运行轨迹优化的版本，可将 `--game-root` 指向已准备好 `data` 与 `reference` 的运行目录。

```powershell
python -B tools/build_player.py --game-root . --output dist/BVN.exe
```

脚本使用 MSVC 的分析引导优化，在临时构建目录内训练并重新链接。产物与根目录的游戏入口分开保存。实际性能请按[运行验证](release.md)用独立场景复测。

## 导出源码

在根目录运行 `python tools/export_source.py` 生成 `dist/BVN-source.zip`。脚本检查允许的目录、二进制素材摘要、机器路径和 ZIP 完整性。新增源码目录时，同步检查导出列表和许可证。
