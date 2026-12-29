# 改版作者指南

使用 Windows 便携包时，直接在[转换工具](../tools/portable/使用说明.md)中选择文件夹。下面介绍源码和命令行用法。

已有完整开发环境和基础资源时，把人物 SWF 拖到 `BVN.exe` 即可试打。程序会自动编译人物代码、处理贴图，再进入练习模式。改动人物后重新导出并拖入即可，无需重新构建播放器。

| 想做什么 | 需要准备什么 |
| --- | --- |
| 查看 SWF 的文档类、入口、ABC 块 | 源码和 Python |
| 把已有 SWF 编译成原生模块 | 再安装 `requirements.txt` 中的编译依赖 |
| 从 AS3 源文件或时间轴工程制作 SWF | 自备适用的 Animate 或 Flex SDK 及工程依赖 |
| 在游戏里试打、导入人物库 | 编译环境、播放器、导入工具和匹配的基础游戏资源 |
| 玩已经配置好的本地人物库 | 播放器、基础资源、已生成的缓存和清单引用的原始文件 |

示例使用 Windows x64 和 PowerShell。命令在源码根目录执行，路径换成自己的。只使用可信且有权使用的本地文件，编译产生的原生代码会在播放器进程中运行。

## 1. 查看并编译一个 SWF

安装 Python 3.14 x64，确认 `python --version` 指向这个版本。在项目根目录创建 `.venv`，拖放导入也会使用它。

```powershell
python -m venv .venv
$py = ".\.venv\Scripts\python.exe"
& $py -m pip install -r requirements.txt
& $py compiler/bvncc.py --help
```

在新 PowerShell 窗口中需要重新设置 `$py` 和 `$swf`。已有 SWF 时直接执行下面的命令。手头只有 AS3 源码时，先看第 2 节。

```powershell
$swf = "D:\Mods\MyHero.swf"
& $py compiler/bvncc.py inspect $swf
& $py compiler/bvncc.py inspect $swf --json
& $py compiler/bvncc.py compile $swf -o .\out\aot
```

- `inspect` 只读文件。看 `Document`、`Export`、`BVN roles` 和每个 DoABC 块的统计。`--json` 还会列出入口类及可解析父类的方法名。DoABC 为 0 时，没有可单独编译的 AS3 字节码。纯图形素材可以随完整资源包导入。
- `compile` 通过项目的 ABC 解析器和 LLVM 编译所有方法体，输出 `mod_<摘要>.obj` 和同名 `.json`。前者由播放器加载，后者记录类、方法、源文件和对象的校验值。内容改变会产生新标识，同名文件不会仅凭名称复用缓存。
- 退出码可用 `$LASTEXITCODE` 查看。0 表示命令完成，1 表示读取或构建失败，2 表示命令参数错误。编译返回 3 表示有方法被 AVM2 校验拒绝，查看清单的 `method_verification_errors`。这些方法只保留报错入口。
- 独立编译适合检查代码。它不处理人物注册、头像、时间轴素材和依赖包。试打时直接传入原始 SWF，播放器会在自己的缓存目录完成导入。`bvncc.py run` 仅供带 `CompatTest.run` 的测试夹具使用。

## 2. 从 AS3 制作输入文件

带时间轴、元件和帧脚本的工程可以用 Animate 发布为 AS3 SWF。保留文档类、元件链接名、帧标签、外部依赖和控制器接口。纯代码工程可以用 Flex 的 `mxmlc`。项目编译器从 SWF 里的 ABC 字节码开始工作，无法直接读取 FLA 或恢复原始 AS3 工程。

源码自带 [EntryProbe.as](../compiler/examples/EntryProbe.as)，只用于验证编译流程，没有可战斗的动作和素材。下面的命令使用已配置 Java、Flex SDK 和 `frameworks/libs/player/32.0/playerglobal.swc` 的本地环境。

```powershell
$sdk = "D:\SDK\flex"
$env:PLAYERGLOBAL_HOME = "$sdk\frameworks\libs\player"
New-Item -ItemType Directory -Force -Path .\out | Out-Null
& "$sdk\bin\mxmlc.bat" -target-player=32.0 -swf-version=32 -source-path=compiler/examples -output=out/EntryProbe.swf -- compiler/examples/EntryProbe.as
$swf = ".\out\EntryProbe.swf"
& $py compiler/bvncc.py inspect $swf
& $py compiler/bvncc.py compile $swf
```

应能看到文档类 `EntryProbe`、角色类型 `fighter` 和 `rejected=0`。实际人物还需要按对应版本的游戏接口实现动作、受击、动画和事件处理。

## 3. 从全新源码准备可试打的环境

只检查人物代码可以跳过本节。已有可运行的 `data` 和 `reference` 时请直接进入第 4 节。

安装 Visual Studio 2022 的 C++ 桌面开发工具、Windows SDK 和 CMake 3.20 或更高版本。按第 1 节建好 Python 环境。构建播放器和导入工具。

```powershell
cmake -S engine -B engine/build -A x64
cmake --build engine/build --config Release --parallel 2
```

将自备的配套主文档和整个 `assets` 复制到以下位置。保留子目录和文件名。源码包没有附带这两项。当前入口要求文档类为 `FighterTester`，单独的改版资源目录或其他版本的 `launch.swf` 不能直接替代它。

```text
BVN.exe
reference/swf_output_344/extracted/swf_output/
    FighterTester.swf
    assets/
        config/    fighter.xml  assistant.xml  map.xml  mission.xml  select.xml  preload.xml
        fighter/
        map/
        ...        其余配套文件原样保留
```

在首次构建时执行一次基础编译。完成后启动播放器。

```powershell
& $py compiler/bvncc.py prepare --jobs 2
if ($LASTEXITCODE -eq 0) { .\BVN.exe }
```

`prepare` 扫描主文档、资源目录和内嵌 SWF，生成 `data/aot`、`data/aot/embedded/registry.json` 和 `data/gfxpack`。已有 `data` 时会停止并保留原内容。要重新构建整套基础资源，请在另一份干净源码中操作，避免覆盖 `data/user` 和人物库。普通人物改动只需重新导入。

### 使用桌面 3.3 原版入口

有完整的桌面 3.3 时，可以单独编译它。输入目录应同时包含 `launch.swf`、`assets` 和该游戏自带的 `Adobe AIR` 目录。下面的两个路径可按本机情况调整。输出目录应在输入目录之外。

```powershell
$original = "D:\Games\BVN-3.3"
$package = "D:\Games\Packages\desktop-3.3"
.\.venv\Scripts\python.exe -B compiler/bvncc.py document $original -o $package --jobs 2
.\BVN.exe --document $package
```

编译器在独立目录中保存应用资源、原生代码、贴图和 SHA-256 清单。原始 SWF 和配置保持不变。再次运行相同命令会校验已有包，源文件或 AIR 版本变动时请使用新的输出目录。已生成的包可以直接用 `--document` 启动，默认存档在包内的 `data/user/`。

此模式使用原版 `launch.swf` 决定角色、菜单、游戏规则和帧率，不会把当前合并库自动套入原版。运行导入库仍然双击同一个 `BVN.exe`。改版如果需要面板私有类或外置 SWF，需要配套资源提供这些定义。

## 4. 试打和合并人物库

以下用法任选一种。单个 SWF 会临时进入练习模式，保留默认库。文件夹导入可能更新默认配置。合并多个完整包时把希望保留的来源一起传入。

```powershell
.\BVN.exe "D:\Mods\MyHero.swf"
.\BVN.exe "D:\Mods\人物合集"
.\BVN.exe "D:\ModA\assets" "D:\ModB\assets"
```

单文件识别会检查文档类及同一 SWF 中可追溯的父类。没有文档类时可识别导出的 `main_mc`。入口方法要保留以下拼写。

| 类型 | 识别条件 |
| --- | --- |
| 主战 `fighter` | 有 `initFighter`，或同时有 `setFighterCtrler` 和 `setFighterMcCtrler` |
| 援助 `assistant` | 有 `setAssistCtrler` |

单文件的配套头像放在同一目录。例如小头像用 `MyHero.png` 或 `MyHero_1.png`，大图、血条和胜利图可分别用 `_b`、`_m`、`_w` 后缀。依赖专用效果库、配置或其他外部文件的角色，优先导入完整资源包。

需要批量构建和校验，又想保留当前默认库时，可直接调用导入脚本。

```powershell
& $py compiler/import_mod.py "D:\ModA\assets" "D:\ModB\assets" --library --no-activate
& $py compiler/import_mod.py "D:\ModA\assets" "D:\ModB\assets" --library --check --no-activate
```

导入会在 `data/mod_cache/` 写入清单和缓存。拖放失败可查 `data/mod_cache/import.log`。保留原始 SWF 和配套目录，移动或替换文件后重新导入。

### 使用 CSV 归档人物库

把包含 `清单` 子目录的归档根目录单独拖到 `BVN.exe` 上。需要保留现有默认库时，可以先从命令行生成候选库。

```powershell
& $py compiler/mod_archive.py "D:\Mods\BVN_archive" --jobs 3
# 检查输出的编号及对应的 audit.json 后，可指定编号试运行
$env:BVN_MOD_PROFILE = "替换为输出的24位编号"
& .\BVN.exe
Remove-Item Env:BVN_MOD_PROFILE
```

脚本加 `--activate` 可在扫描后切换默认库。可选的 `--reuse 旧库编号` 只从相同内容的 SWF 复用配套效果和缺失头像。拖放会尝试从当前默认库复用。可用 `--opening 主战ID1 主战ID2` 指定初始光标和练习组合。

归档格式为 UTF-8 CSV，文件名使用 `CRC32__原文件名.swf`。三张表都要有相对目录 `folder` 和来源包 `packs`，多个来源用 `|` 分隔。

| 清单目录中的文件 | 读取内容 |
| --- | --- |
| 人物SWF明细.csv | `swf`、`crc`，可选 `character`、`franchise`、`tier` |
| 辅助清单.csv | `swf`、`crc`，可选 `assist`、`franchise`、`tier` |
| 地图清单.csv | 从 `fileCrc` 的文件名列表中取 SWF，多个文件用 `|` 分隔，可选 `map` |

导入器按 SWF 入口识别主战和援助，优先从 `原包配置/来源包/` 中的 XML 读取名字、起始帧和参数。同类型下内容相同或原文件名和大小都相同的条目只保留一个。完整扫描记录和跳过原因在 `data/mod_cache/profiles/<编号>/audit.json`。

首次出战会为缺少缓存的影片编译脚本、处理贴图，窗口标题会显示进度提示。请保留原始归档、`.venv` 和 `compiler`。不完整的外部效果库需要由改版作者补齐。失败时检查 `data/mod_cache/logs`。

选人时用滚轮或 PgUp / PgDn 翻页，Home / End 跳到首尾页，也可点右上方的分页条。悬停查看版本名，点击确认。选地图时点刻度可快速定位，滚轮逐张切换，点击预览图确认。

归档库有多页时，按 `F2` 或点击页码左边的排序按钮切换视图。默认排序沿用清单，系列排序把同一系列中同名人物的不同版本放在一起，等级排序按清单的 S+、S、A、B、C、D、E 顺序排列。没有等级的条目排在有等级的条目后。切换视图回到第一页，保留已锁定的人物和随机格位置。进入下一轮选择时恢复默认顺序。

## 5. 排查编译和加载问题

如果人物可以被识别却无法出战，先用 `inspect --json` 确认入口，再检查编译输出中的 `rejected` 和清单中的 `method_verification_errors`。若编译正常，按资源包的原始目录结构检查外部 SWF、面板类及特效依赖。单个 SWF 不能提供改版面板中的私有定义。

复现异常时保留输入文件摘要、帧号、触发步骤和错误码。导入报告中可能含有个人目录，请在分享之前检查内容。

## 6. 替换归档库菜单插画

在游戏根目录新建 `data/menu/`，放入自己有权使用的插画，重启游戏生效。每个名字只保留一种格式。按 `.png`、`.jpg`、`.jpeg` 的顺序查找，单个文件上限为 16 MiB。

| 文件名（不含扩展名） | 位置 |
| --- | --- |
| `team` | 标题第一张、小队、斗士 |
| `single` | 标题第二张、单人、地图 |
| `option` | 游戏设置、按键设置 |
| `training` | 练习、援助 |
| `credits` | 制作组入口 |
| `more` | 更多游戏入口 |

界面按 4∶3 视口等比铺满，边缘会裁掉。建议把面部放在画面中上部，左侧留给菜单，右下留给模式名。插画缺失时优先显示 `team`，全部缺失时仍可在深色底上操作。更换图片不影响选人、出招、按键存档或 SWF 缓存。

源码导出不包含 `data/menu/`。将游戏交给其他人运行时，请单独准备可分发的插画。
