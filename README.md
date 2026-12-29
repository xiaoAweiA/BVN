# BVN

我给《死神 VS 火影》写了个 Windows 运行时，目前主要用 3.3 桌面版测试。菜单、出招和判定都沿用原来的 AS3 代码。

做改版的话，先按[改版指南](docs/modding.md#3-从全新源码准备可试打的环境)配好基础资源。以后每次改完人物，把新导出的 SWF 拖到 `BVN.exe` 上就能试招。

## 构建播放器

我用的是 Windows x64、Python 3.14、VS 2022（C++ 桌面开发和 Windows SDK）和 CMake 3.20 以上版本。在项目根目录打开 PowerShell。

```powershell
python -m venv .venv
.\.venv\Scripts\python.exe -m pip install -r requirements.txt
cmake -S engine -B engine/build -A x64
cmake --build engine/build --config Release --parallel 2
```

## 运行 3.3

把 `$game` 换成你自己的 3.3 目录，里面要有 `launch.swf`、`assets` 和 `Adobe AIR`。

```powershell
$game = "D:\Games\BVN-3.3"
.\.venv\Scripts\python.exe compiler/bvncc.py document $game -o .\out\3.3
.\BVN.exe --document .\out\3.3
```

以后启动只用最后一行。

[编译单个 SWF](docs/modding.md#1-查看并编译一个-swf) · [开发说明](docs/development.md) · [MIT](LICENSE)
