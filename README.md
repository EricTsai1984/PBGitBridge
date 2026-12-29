# PBGitBridge

> **下载安装包**：[PBGitBridge v1.3 Release](https://github.com/EricTsai1984/PBGitBridge/releases/latest) → 附件 `PBGitBridge_v1.3.zip`（14.1 MB，含 python64、DLL、安装脚本与手册）

PowerBuilder（PB9 / PB12.6）MSSCCI 源控接口到 Git 的桥接插件，让 PB IDE 内的
签入 / 签出 / Get Latest Version / 刷新状态直接操作 Git 仓库（push / pull --rebase
/ 自动导入 PBL），无需退出 IDE。

## 功能亮点

- **MSSCCI 完整实现**：SccInitialize / OpenProject / QueryInfo(Ex) / Get / Checkin /
  Checkout / AddFromScc 等，PB9 与 PB12.6 双版本兼容
- **Get 即加载**：`PullOnGet=1` 时拉远端 → checkout 对象源码 → ORCA 增量导入 PBL，
  PB 不用重启（`OnlineImportOnGet`）
- **pbg 自动同步**：Get 后自动把 `ws_objects` 权威 pbg 条目合并进 PB 读取的根目录
  pbg 副本（PB12.6 不对 pbg 发 Get 的坑）
- **冲突自动合并**：Check In 的 rebase 撞冲突时自动提取三方版本、调起合并工具
  （TortoiseGitMerge 注册表自动探测 / 模板配置）、写回、staging、`rebase --continue`
  → push
- **无常驻进程**：git 在 PB 外的代理进程执行（规避安全策略对 PB 进程内 spawn 的
  拦截），代理按需自动拉起、空闲自动退出
- **绿色安装**：`install.bat` 每用户注册（HKCU + HKLM 32 位视图），自带 python64，
  不写系统目录

## 目录结构

```
src/pbgitbridge.c        MSSCCI 提供商主 DLL（约 4000 行）
src/pbgitbridge_agent.c  原生 C 版 git 代理（命名管道协议 PB9GIT01/PB9RSP01）
pbgitbridge_agent.py     python 版 git 代理（默认使用，配套 python64/ 绿色运行时）
src/pbgit_sync.c         PBGitSync.exe：关 PB → pull → ORCA 批量回灌 → 重开 PB
src/pbgit_import.c       pbgit_import.exe：按 pbg 映射批量 ORCA 导入（小批+重试）
src/test_*.c             MSSCCI 测试桩（open/query/get/checkin/conflict E2E 等）
build.bat                一键编译（MinGW32），产物自动部署到 E:\PBGitBridge
docs/                    使用手册、故障排查手册
```

## 快速开始

1. 从 [GitHub Releases](https://github.com/EricTsai1984/PBGitBridge/releases/latest) 下载 `PBGitBridge_v1.3.zip`；
2. 解压发布包（含 python64）到固定目录，右键 `install.bat` 管理员运行；
3. 重启 PB，Source Control 里选 **PB Git Bridge**，连上工作区即可开始。

**零配置**（v1.3 起）：仓库根从工作区连接自动向上找 `.git`；`.pbw` 自动扫描
工作区目录（多个 .pbw 时优先选与目录同名的）；`PB90.EXE` 自动读 Sybase 安装
注册表（Location 值，任意安装盘）再退回常见路径。`bridge.ini` 只需按需微调
（`PullOnGet` / `MergeTool` / 多仓库时用 `Repo=` 指认主仓库等，见使用手册 §5）。

详见 `docs/使用手册.md`；排障见 `docs/故障排查手册.md`。

## 构建

```
build.bat   （依赖 tools/mingw32 32 位工具链，见发布包）
```

## 许可与免责声明

本项目采用 [MIT License](LICENSE) 开源，使用前请务必阅读 [免责声明](DISCLAIMER.md)：
本工具会执行 rebase / push / PBL 导入等改变工作区与远端历史的操作，请自行做好备份。
本项目为第三方社区工具，与 SAP / Sybase / PowerBuilder 官方无关。
