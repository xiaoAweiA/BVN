# BVN

我写的一个 Windows 版 BVN 运行时和 SWF 编译器，主要用 3.3 桌面版测试。

## 直接用

[下载 Windows x64 便携版](https://github.com/xiaoAweiA/BVN/releases/latest/download/BVN-Windows-x64.zip) · [版本记录](https://github.com/xiaoAweiA/BVN/releases)

解压后双击 `BVN.exe`，把自己的游戏文件夹拖进去，点「转换游戏」。完成后就能启动，无需安装 Python、CMake 或 Visual Studio。

改完人物再选同一个文件夹。工具会一起处理外带和内嵌的 SWF，按内容跳过已编译的部分，原文件不动。只想批量编译素材也可以直接拖文件夹。

## 自己编译

想改内核或调试 AS3，可以从[手动编译和调试](docs/development.md)开始。做人物和导入改版看[改版指南](docs/modding.md)。

[便携版用法](tools/portable/使用说明.md) · [打包](tools/portable/README.md) · [MIT](LICENSE)
