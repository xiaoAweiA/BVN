#include "mod_launcher.hpp"
#include <windows.h>
#include <memory>
#include <fstream>

namespace bvn {
namespace {
using Handle=std::unique_ptr<void, decltype(&CloseHandle)>;
namespace fs=std::filesystem;

// Keep the UI responsive during the optional first import. The worker owns
// only its output log and private, atomically published cache files.
struct ImportWindow {
    HWND window=nullptr, status=nullptr;
    HFONT font=nullptr;
    explicit ImportWindow(bool visible) {
        if (!visible) return;
        auto instance=GetModuleHandleW(nullptr);
        const int width=490, height=154;
        RECT area{};
        SystemParametersInfoW(SPI_GETWORKAREA,0,&area,0);
        window=CreateWindowExW(WS_EX_DLGMODALFRAME,L"STATIC",L"BVN  |  改版资源",
            WS_POPUP|WS_CAPTION|WS_CLIPCHILDREN|SS_WHITERECT,
            (area.left+area.right-width)/2,(area.top+area.bottom-height)/2,width,height,
            nullptr,nullptr,instance,nullptr);
        if (!window) return;
        status=CreateWindowExW(0,L"STATIC",L"",WS_CHILD|WS_VISIBLE|SS_CENTER,
            5,25,width-18,82,window,nullptr,instance,nullptr);
        font=CreateFontW(-17,0,0,0,FW_NORMAL,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS,CLEARTYPE_QUALITY,DEFAULT_PITCH,L"Microsoft YaHei UI");
        if (font) SendMessageW(status,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        update(0);
        ShowWindow(window,SW_SHOWNORMAL);
        UpdateWindow(window);
    }
    void update(unsigned seconds) const {
        if (!status) return;
        std::wstring text=L"正在检查 SWF、编译脚本并准备贴图   "+std::to_wstring(seconds)+
                          L" 秒\r\n\r\n首次导入可能需要几分钟。完成后将自动进入游戏。";
        SetWindowTextW(status,text.c_str());
    }
    ~ImportWindow() {
        if (window) DestroyWindow(window);
        if (font) DeleteObject(font);
    }
};

} // namespace

std::string importModAssets(const std::vector<fs::path>& sources, bool visible, std::string& singleProfile) {
    if (sources.empty()) return "请先选择一个或多个资源包。";
    const auto& source=sources.front();
    std::error_code ec;
    singleProfile.clear();
    const bool single=fs::is_regular_file(source,ec) && !_wcsicmp(source.extension().c_str(),L".swf");
    if (!single && !fs::is_directory(source,ec))
        return "请选择人物 SWF、人物文件夹或包含 config 的 assets 目录。";
    if (sources.size()>1) for (const auto& dir:sources)
        if (!fs::is_directory(dir,ec)) return "合并导入时请一起拖入多个完整资源目录。";
    auto python=fs::absolute(L".venv/Scripts/python.exe",ec);
    if (ec || !fs::is_regular_file(python,ec) || !fs::is_regular_file(L"compiler/import_mod.py",ec))
        return "缺少导入工具。请在项目目录中准备 .venv 和 compiler/import_mod.py。";
    fs::create_directories(L"data/mod_cache",ec);
    if (ec) return "无法创建改版缓存目录 data/mod_cache。";
    SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES),nullptr,TRUE};
    const auto raw=CreateFileW(L"data/mod_cache/import.log",GENERIC_WRITE,FILE_SHARE_READ,&inherit,
                               CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if (raw==INVALID_HANDLE_VALUE) return "无法写入导入日志，请检查是否有其他导入任务正在运行。";
    Handle log(raw,CloseHandle);
    auto input=CreateFileW(L"NUL",GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE,&inherit,OPEN_EXISTING,0,nullptr);
    if (input==INVALID_HANDLE_VALUE) return "无法启动改版导入工具。";
    Handle nullIn(input,CloseHandle);
    // Directory names are passed directly to CreateProcessW, with no shell.
    auto cmd=L"\""+python.wstring()+L"\" -X utf8 -u compiler/import_mod.py";
    for (const auto& dir:sources) {
        auto folder=dir.lexically_normal();
        if (folder.filename().empty() && folder.has_relative_path()) folder=folder.parent_path();
        if (!folder.has_relative_path()) return "请选择具体的资源目录。";
        cmd+=L" \""+folder.wstring()+L"\"";
    }
    if (single) cmd+=L" --no-activate --result data/mod_cache/last_single.txt";
    else cmd+=L" --result data/mod_cache/last_folder.txt";
    STARTUPINFOW si{};
    si.cb=sizeof(si);
    si.dwFlags=STARTF_USESTDHANDLES|STARTF_USESHOWWINDOW;
    si.wShowWindow=SW_HIDE;
    si.hStdInput=input;
    si.hStdOutput=si.hStdError=raw;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(python.c_str(),cmd.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&pi))
        return "无法在当前项目内启动改版导入工具。";
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess,CloseHandle);
    ImportWindow progress(visible);
    auto started=GetTickCount64();
    unsigned shown=0;
    for (;;) {
        auto result=MsgWaitForMultipleObjects(1,&pi.hProcess,FALSE,500,QS_ALLINPUT);
        if (result==WAIT_OBJECT_0) break;
        if (result==WAIT_FAILED) return "无法读取改版导入进度。";
        MSG msg;
        while (PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        auto seconds=unsigned((GetTickCount64()-started)/1000);
        if (shown!=seconds) { shown=seconds; progress.update(shown); }
    }
    DWORD code=1;
    if (!GetExitCodeProcess(pi.hProcess,&code) || code)
        return "导入失败。请检查 SWF 是否包含主战或援助接口。详情见 data/mod_cache/import.log。";
    {
        std::ifstream result(single ? "data/mod_cache/last_single.txt" : "data/mod_cache/last_folder.txt");
        if (!(result>>singleProfile) || singleProfile.size()!=24 ||
            singleProfile.find_first_not_of("0123456789abcdef")!=std::string::npos)
            return "未能读取人物导入结果。";
    }
    return {};
}
} // namespace bvn
