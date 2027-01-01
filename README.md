# ModAVDExtras：ModAVD 的截图和输入库

**简体中文** | [English](README.en.md)

<!-- README.md 和 README.en.md 逐节对应：改了其中一份，请在同一个 PR 里把另一份也改了。 -->

- [这是什么](#这是什么)
- [状态](#状态)
- [接口](#接口)
- [兼容外壳 external_renderer_ipc.dll](#兼容外壳-external_renderer_ipcdll)
- [编译和测试](#编译和测试)
- [许可证](#许可证)

## 这是什么

一个 C 库：从 [ModAVD](https://github.com/ModAVD/ModAVD) 实例直接取画面，在宿主这边点击、按键和打字，不启动 adb 程序。给自动化框架接入用，MAA（v6.23.0 起）和 MaaFramework 已经接入。用 MAA 的照[用 MAA 连 ModAVD](https://modavd.github.io/guide/maa) 设置。

- 画面来自模拟器自己的共享内存。ModAVD 管理器开机时带启动参数 `-share-vid`，模拟器把每一帧写进一块按控制台端口命名的共享内存。
  - Windows 上叫 `SHM_videmulator<端口>`，Linux、macOS 上叫 `/videmulator<端口>`；
  - 内容是 24 字节的头（宽、高、fps、帧号、时间戳），后面跟 BGRA 像素。
- 库负责：
  - 按 adb 地址找到实例的控制台端口；
  - 共享内存没开时，用控制台命令 `screenrecord webrtc start` 把它开起来（ModAVD 新引擎没有这条命令，只看启动参数）；
  - 拷出一帧，换成调用方要的格式；
  - 遇到新帧写到一半时重拷；
  - 告诉调用方现在能不能用。
- 点击走模拟器控制台的 `event send`，发标准的多点触控事件（槽位、跟踪编号、坐标、压力），到达模拟器自己的虚拟触屏：安卓看到的是屏幕上的手指，和在模拟器窗口里点一样，不是应用注入的事件，客体里也不用装东西。最多 10 根手指。
- 按键和文字也走控制台（接口版本 3）：
  - 按键（`modavd_key`，安卓 KEYCODE）：控制台有 `event key` 命令时（`MODAVD_CAP_KEY`），按的是模拟器键盘上的键，返回、主页、多任务这些也在内。ModAVD 新引擎没有这条命令，只有能打出字符的键可用。
  - 文字（`modavd_input_text`，UTF-8）：控制台有 `ime` 命令、编辑框有焦点、ModAVD 的宿主输入法在用时，原样交给编辑框，任意语言；否则 ASCII 用键盘打。两样都不满足时返回 `MODAVD_E_UNSUPPORTED`，什么都不打。ModAVD 新引擎没有 `ime` 命令，库直接连实例里的宿主输入法（ModAVDHostIME 1.2.0 起）：借用 ModAVD 自己的 adb 服务到达它的套接字，端口按库所在的 ModAVD 目录里的 `mas-avd.json` 取，所以要用 `extras\` 里的那份库。发送前先核对对面确实是它，返回 `MODAVD_OK` 表示输入法已把全部文字交给编辑框。
- 库**不自己退回 adb**（不调用 `adb shell input`）：出错时返回错误码，让调用方按自己的规则换别的办法。
- 控制台出问题时分两种（接口版本 4）：`MODAVD_E_NOT_FOUND` 是端口连不上，模拟器没在运行；`MODAVD_E_NO_REPLY` 是连上了但没有回应，模拟器卡住了，或者正在崩溃退出。以前这两种都是 `MODAVD_E_NOT_FOUND`。原因也写进 `modavd_set_log()` 的日志。
- 只依赖系统库：Windows 上是 `KERNEL32`、`WS2_32`，C 运行库静态链接；POSIX 上是 `shm_open`、`mmap` 和套接字。

## 状态

- 截图（接口版本 1）、点击（接口版本 2，`MODAVD_CAP_TOUCH`）、按键和文字（接口版本 3，`MODAVD_CAP_KEY`、`MODAVD_CAP_TEXT`）。
- 各平台的库在 [Release](https://github.com/ModAVD/ModAVDExtras/releases)：

| 平台 | 文件 | 情况 |
|---|---|---|
| Windows x64 | `modavd_extras.dll`、兼容外壳 `external_renderer_ipc.dll` | 随 ModAVD 整包提供，MAA 和 MaaFramework 直接使用 |
| macOS arm64 | `libmodavd_extras.dylib` | 发版必备。Next 需要启用了共享画面的自编引擎。 |
| Linux x64 | `libmodavd_extras.so` | CI 构建、单元测试及官方 Android Emulator 端到端测试 |

## 接口

完整说明在 [include/modavd_extras.h](include/modavd_extras.h)。用法大致是：

```c
#include "modavd_extras.h"

modavd_open_params p = { sizeof(p) };
p.adb_address = "127.0.0.1:20011";   /* 或 "emulator-20010"；adb 端口 = 控制台端口 + 1 */
p.client_name = "my-tool 1.0";
modavd_handle h;
if (modavd_open(&p, &h) == MODAVD_OK) {
    modavd_frame_info info = { sizeof(info) };
    modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info);          /* 先问尺寸 */
    void* buf = malloc((size_t)info.stride * info.height);
    int rc = modavd_capture(h, 0, MODAVD_FMT_BGR, 0, buf, (size_t)info.stride * info.height, &info);
    /* rc: MODAVD_OK；MODAVD_E_NOT_READY 还没有画面（刚开流、第一帧没到时也是这样，稍后再调）；
     *     MODAVD_E_RESIZED 要重新 open */
    free(buf);
    modavd_close(h);
}
```

- 所有函数返回 `MODAVD_OK`（0）或负的 `MODAVD_E_*`。
- Linux、macOS 上 `modavd_open` 默认先经控制台开流（`screenrecord webrtc start`），所以控制台要连得上、鉴权要能过；模拟器退出后旧的共享内存可能还在，不开流会拿到上次的旧画面。确定映射属于当前实例而且已经在开流的，带 `MODAVD_OPEN_NO_START` 跳过控制台。ModAVD 新引擎没有这条命令，要带这个标志。
- macOS 和 Linux 的 Next 客户端先检查 `modavd_api_version() >= 5`，再用 `MODAVD_OPEN_NO_START | MODAVD_OPEN_WATCH`。把可信 SDK 中的 QEMU 绝对路径传给 `producer_path`。需要输入时，把隔离主目录中的私有令牌文件绝对路径传给 `console_token_path`（macOS 为 `runtime/next/home/.emulator_console_auth_token`），仅截图时传空指针。库会复制两个路径。每次读取都检查写入进程，进程退出后下次读取会释放旧映射并返回 `NOT_FOUND`，每秒最多尝试四次重连。每次鉴权都会检查接收连接的进程并重新读取令牌。断连时不会重发结果未知的操作。
- 仅能传 v4 字段的客户端可以传 `modavd-next:/绝对路径/next.conf` 作为地址，并填写控制台端口。对于只传 `emulator-端口` 的客户端，集成程序可以只给目标子进程设置 `MODAVD_NEXT_PROFILE`，值为同一个文件的绝对路径。两种调用都传零标志位。库会验证端口和实例，直接接入现有画面并监视写入进程。不要全局设置该变量。
- 绑定文件使用当前用户独占的普通文件，权限为 `0600`。按顺序写六行 UTF-8 文本，每行以 LF 结束。第一行为 `modavd-next-v1`，后五行依次为十进制控制台端口、实例编号、实例目录的十进制 `st_dev:st_ino`、工作区真实绝对路径和 QEMU 可执行文件真实绝对路径。连接器应从已验证的管理器读取这些值。重建实例后请重新导出。文件中无需写入令牌。
- 结构体开头是 `size`，以后加字段不破坏旧的调用方。
- `modavd_api_version()` 每加一个函数或错误码就加一，函数从不删。`modavd_capabilities()` 说明这个实例能做哪些事。
- `modavd_frame_info` 里有帧号和时间戳：调用方可以据此跳过重复帧，也能分清「画面没变」和「模拟器卡住」。

## 兼容外壳 external_renderer_ipc.dll

给 v6.23.0 以前的 MAA 和其他只认 MuMu 截图接口的工具用。这些工具到 MuMu 安装目录下载入 `shell\sdk\external_renderer_ipc.dll`，再按名字取 `nemu_connect`、`nemu_disconnect`、`nemu_get_display_id`、`nemu_capture_display` 四个函数。

- 本仓库编出的同名 DLL 就导出这四个函数，内部用的是同一套截图代码（静态编进去，不依赖 `modavd_extras.dll`）。
- 它不导出输入函数，点击用工具自己的办法，MAA 用 MaaTouch。
- ModAVD 整包把它放在 `<ModAVD 根目录>\mumu-shim\shell\sdk\`。在工具里把 MuMu 安装路径填成 `<ModAVD 根目录>\mumu-shim`，实例编号填控制台端口。
- 实例编号也可以直接填 ModAVD 的编号（0–9）。外壳按根目录 `mas-avd.json` 的 `portBase` 算控制台端口（没写就是 20000），即 `portBase + 10×编号`。
- MAA 的逐步设置见[旧版 MAA：按 MuMu 配](https://modavd.github.io/guide/maa#mumu)。

只能在 Windows 上用。

## 编译和测试

**Windows**（Visual Studio 2022 或 Build Tools，加上 CMake 和 Ninja）：

```powershell
pwsh -NoProfile -File .\build.ps1          # 产物和 SHA-256 在 out\ 下
```

`-CMake`、`-Ninja` 可以指定这两个程序的路径。MSVC 编译带 `/Brepro`，同一份源码、同一套工具编出的 DLL 逐字节相同。

**Linux、macOS**：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

单元测试不需要模拟器：用一块按同样格式建的假共享内存，测格式转换、出错语义、地址解析。Windows 上另测兼容外壳：照 MaaCore 的方式载入它、按名字取函数、截图。

在 ModAVD 实例上量截图延迟由维护者在本机做，结果写在 PR 里。

PR CI 在 Linux ASan/UBSan、Linux TSan 和 MSVC ASan 下运行全套测试。Linux ARM64 将向量转换（包括尾段和未对齐缓冲区）与独立逐像素参考逐字节比较。检查器只用于单独的 CI 构建目录。另测有界的合法帧、UTF-8 往返、并发截图与输入、生产者更换和句柄生命周期。`tests/fuzz/` 是模糊测试（任意帧头、文字和控制台回复），每个 PR 各跑 3 分钟，每周各跑 40 分钟。各平台与最新正式版附件比较导出项；Linux 用旧头文件编译客户端，在新库上开共享帧并核对像素。

`tests/emulator/` 在 CI 上开官方 Android Emulator，用自写的小应用核对截图、触摸、按键和文字，以及模拟器退出、重启、换分辨率后能否接着用。PR 用固定版本的模拟器和系统镜像，每周另用最新版跑一次。截图和应用画的图逐像素比较，只有渐变和四角过渡处的红绿两色允许差 1；画面在动时，每轮最多容许 2 帧上下拼接的画面，另行记录、不算完整帧。官方模拟器没有 ModAVD 的帧序号、`event key` 和宿主输入法，测试也只在 Linux 上跑，这些都没有覆盖。手动运行 CI 时勾选 `mutation`，会故意给出 11 种错误结果，确认都被查出。

## 独立发版

有写权限的人在组织仓库 `main` 的已合入提交上推新的 `vX.Y.Z` 标签就发版，不需要单独的改号 PR。发版前确认用户可见改动都带有 `changelog.d/` 中英说明。有新增（`feat`）或移除（`remove`）升第二位；只有修复（`fix`）或变更（`change`）升第三位；第一位只在维护者决定时升。

下面用 `vX.Y.Z` 表示新版本；替换后，从要发布的 `main` 提交运行（`origin` 指向组织仓库）：

```sh
git tag vX.Y.Z && git push origin vX.Y.Z
```

不要在网页上建草稿 Release 来造标签。CI 只接受指向 `main` 历史的标签，发布时沿用该标签，自动生成上一个标签以来新增的公告和 `SHA256SUMS.txt`。

`gh release create` 带附件时先建草稿再上传；若上传失败留下草稿，重跑前先删除草稿 Release，保留原 tag。

CMake 的默认版本仅供开发。发版 CI 从标签传入 `MODAVD_EXTRAS_VERSION`，Windows、Linux 和 macOS 均须通过。构建失败可在 `main` 的 Release 页面用已有的未发布标签重试。本地复现可运行 `./build.ps1 -Version X.Y.Z`，填不带 `v` 的三段版本。

## 许可证

- 本库按 GNU Lesser General Public License 第 3 版或（由你选择）任何更新的版本授权（LGPL-3.0-or-later）。
  - [LICENSE](LICENSE) 是 LGPL-3.0 的正文；
  - [COPYING](COPYING) 是它所补充的 GPL-3.0 的正文。
- 载入这个库的程序不受 LGPL 约束；改了库本身，改过的库要按 LGPL 开源。
- 本库只收我们自己写的代码。来自 GPL、AGPL 项目（比如 MaaCore）的代码不进这个仓库，见 [CONTRIBUTING.md](CONTRIBUTING.md)。
- `scripts/` 下的仓库检查脚本和许可证另算，见 [NOTICE](NOTICE)。
