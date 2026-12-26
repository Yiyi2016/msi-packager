# 原生 MSI 打包工具

这是一个 C++17 / Win32 原生 GUI 程序。它通过 Windows Installer Automation COM 对象直接创建 MSI 数据库和写入 MSI 表，不调用 WiX、Orca、`msiexec` 或外部打包程序。程序内部生成无压缩的 Cabinet 格式 CAB，并将 CAB 作为 MSI 内嵌流写入 `_Streams` 表，由 `Media` 表引用。

## 编译

在安装了 MinGW-w64 和 Windows SDK/系统导入库的 Windows 命令提示符中运行：

```bat
g++ -std=c++17 -O2 -municode -mwindows msi_packager.cpp -o msi_packager.exe -lole32 -loleaut32 -luuid -lcomctl32 -lcomdlg32 -lgdi32
```

Windows Installer 服务/Automation COM 必须已在目标 Windows 系统上可用。编译器无需 MSI SDK 头文件；程序通过 `IDispatch` 调用 Windows Installer Automation API。

## 使用

1. 输入软件名称、`major.minor.build` 格式的版本号和固定 UpgradeCode。
2. UpgradeCode 必须是该软件所有版本共用的 GUID；首次生成后请保存并在后续版本继续使用。每个 MSI 会自动生成新的 ProductCode 和每文件独立的 Component GUID。
3. 选择主程序 EXE；用“选择链接库”按钮可多选要随程序部署的运行时 DLL。
4. 设置“默认安装根目录”。默认值为 `%LOCALAPPDATA%`，安装时会在该目录下创建 `{软件名称}` 文件夹。也可输入 `%LOCALAPPDATA%\子目录` 或完整绝对路径（例如 `D:\Apps`）；安装包会在所选根目录下追加软件名称。选择输出路径并开始打包；如果文件名尚未以 `.msi` 结尾，程序会追加 `.msi`，保留名称中已有的点号和版本数字。仅主 EXE 和手动选择的 DLL 会被打包。如需额外运行时 DLL，请在打包时一并选择。
5. 默认情况下，生成的 MSI 会在“安装位置”页提供可编辑路径框，允许用户修改完整安装路径。勾选“安装时禁止修改安装路径”后，该路径框会锁定，且安装时使用打包器设置的默认路径。
6. 安装包使用 MSI `Upgrade` 表、`FindRelatedProducts`、`RemoveExistingProducts` 和降级检测条件实现 Major Upgrade；低版本卸载安排在新文件安装之前。桌面和开始菜单快捷方式、当前用户应用卸载注册均由 MSI 标准表/标准动作完成。

生成的 MSI 提供中文欢迎页、安装位置页、安装前确认页、进度页和安装成功完成页。默认安装到当前用户的 `%LocalAppData%\{软件名称}`，通常无需管理员权限；如果指定其他目录，请确保当前用户对该目录有写入权限。安装完成后会在桌面和开始菜单创建指向主程序的快捷方式；卸载时由 Windows Installer 自动移除。

本工具不添加许可协议页。CAB 使用 CAB 原生的未压缩数据块和有效的 DOS 日期字段，因此不需要额外压缩库或外部工具。
