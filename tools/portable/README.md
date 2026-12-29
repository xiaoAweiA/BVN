# Windows 便携包

需要重新打包时，在源码根目录用 Windows x64、Python 3.14、VS 2022 C++ 桌面工具、Windows SDK 和 CMake 3.20 或更高版本运行以下命令。

```powershell
python tools/portable/package.py
python tools/portable/check.py dist/BVN-Windows-x64.zip
```

第一条生成 `dist/BVN-Windows-x64.zip`。第二条用临时目录里的小型 SWF 检查转换，不依赖游戏文件。解压后的使用方法见[使用说明](使用说明.md)。

构建脚本用静态 CRT 编译播放器和贴图工具。向导用 Windows 自带的 .NET Framework C# 编译器。运行转换时只调用包内的 Python 和编译工具。

打包脚本首次运行会下载 [CPython 3.14.11 Windows 嵌入版](https://www.python.org/downloads/release/python-31411/)和 [llvmlite 0.50.0](https://pypi.org/project/llvmlite/0.50.0/)。两项都检查 SHA-256。可以把这两个文件提前放进 `build/portable`，或用 `--cache` 指定目录。原生文件已由上述脚本构建时，可用 `--skip-native` 只重新打包。

桌面版导出的 `BVN.exe` 会读取同目录下的 `document.json`。可以整体移动该游戏目录。人物试打版还会用到原始人物包，移动素材后需要重新导入。
