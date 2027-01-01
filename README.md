# AnimeS5

PS5 一站式追番弹幕平台。兼容 [Kazumi](https://github.com/Predidit/Kazumi) 的规则格式，可直接导入
[KazumiRules](https://github.com/Predidit/KazumiRules) 规则仓库。

## 安装

**前置条件**（缺一不可）：

- 已越狱的 PS5，固件 **13.6**（公开越狱上限为 13.60）
- **kstuff**（或 kstuff-ng）已加载
- **ShadowMountPlus 1.7beta6+**（文件夹 title 加载器）

**步骤**：

1. 用 **PS5upload** 连接主机，把 `PPSA99505` 整个文件夹传到 `/data/homebrew/`
   - PS5upload 会把它识别为应用文件夹（依据是 `sce_sys/param.json`）
   - 也可以先解压 `AnimeS5-PS5-v1.0.14.zip` 再上传，或用 FTP 传到同一路径
2. 等 ShadowMountPlus 自动挂载，桌面会出现 **AnimeS5** 图标
3. 打开即可。首次进入会自动加载默认规则

> 不要只传 `eboot.bin`：文件夹里的 `sce_module/libc.prx`、`sce_sys/`、`resources/` 都是运行必需。

## 界面

大屏 MD3 布局：顶部一级菜单栏，中间内容，**右下角按键提示**。

| 一级菜单 | 内容 |
|---|---|
| **搜索** | 关键词搜索 + 筛选面板（排序、标签、星期、季度、评分、NSFW） |
| **推荐** | 热门番组（对齐 Kazumi，可按标签筛选），**默认启动页** |
| **时间表** | 每日放送，可切换季度 |
| **追番** | 本地收藏，按在看/想看/看过/搁置/抛弃分组，可与 Bangumi 同步 |
| **我的** | 历史、下载、规则管理、播放设置、快捷轮盘、弹幕设置、网络与代理、界面、同步、存储、日志、关于 |

- **L1 / R1** 切换一级菜单
- 启动页可在「我的 → 界面 → 启动页面」更改
- 主题配色可在「我的 → 界面 → 主题配色」切换（7 套 MD3 种子色）
- **界面大小**（界面 → 界面大小）：100% / **125%（默认）** / 150% / 175% / 200%，即时生效
- **番剧显示样式**（界面 → 番剧显示样式）：卡片网格（列宽自动铺满整行）/ 双列详情 /
  三列详情 / 详细列表；推荐、搜索、时间表、追番通用
- **背景样式**（界面 → 背景样式）：默认「渐变背景」——上半屏显示番剧图片，向下渐隐到
  主题背景色（浅色主题下渐隐为白色）；可切换「纯色背景」

## 规则

「我的 → 规则管理」：

- **导入规则**：打开规则目录页，列出 KazumiRules 仓库中所有规则，选中条目后才下载并导入该规则
- **全部更新**：下载 KazumiRules 仓库全部规则
- **规则仓库**：自定义仓库地址（须为 raw 文件地址，不能是 GitHub 网页地址）
- **新建/编辑规则**：XPath 与 API 两种模式，带校验

规则仓库按 gh-proxy → ghfast → gh-proxy.com → ghproxy.net → jsDelivr → fastly →
GitCode → 直连 依次回退；番剧条目按 镜像 → 官方 → 内置离线快照 依次回退；
网络失败时界面直接显示错误代码（如 `错误代码 6（无法解析主机）`）。

文本输入（搜索、规则仓库、代理、令牌）使用系统输入法（支持中文）；若系统输入不可用，
自动回退到应用内屏幕键盘（方向键移动、A 确定、B 取消、X 清空、Y 删除，含快捷中文词）。

界面以 1536×864（默认，特大 125%）等逻辑画布排版，PS5 原生以 3840×2160（4K）渲染，
borealis 自动放大到 4K（标准 100% 时为 1920×1080）。
首页与时间表在启动时立即显示内置离线快照，联网成功后自动替换为在线数据。

## 联网说明（PS5 原生标题）

- DNS 使用 `sceNetResolver` 的有限超时实现（`scripts/ps5/title/netdb_shims.c`，3 秒 ×1 次
  重试），替代 SDK libc 中无超时的 `netdb.o`；HTTP 请求前主动解析并缓存 10 分钟
- 每个 socket 启用主机私有的非阻塞选项 `SO_NBIO (0x1200)`，配合 `--wrap=fcntl`
- 代理（HTTP / SOCKS5）修改后立即生效；HTTP 代理与 SOCKS5h 由代理端解析目标域名
- 热门榜 / 时间表 / 搜索的多数据源并发请求，单页最长约 5.5 秒；页面另有 15 秒看门狗
- 失败时页面显示红色错误横幅，按 A 打开诊断页查看每个数据源的完整错误代码
- 只协商 `gzip, deflate` 压缩：主机版 libcurl 的 zstd 解压会在收到 zstd 响应时崩溃
  （gh-proxy、dm84 等 Cloudflare 站点），因此不向服务器声明 zstd
- **联网测试**（我的 → 网络与代理 → 联网测试）会检测系统时间、7 个域名的 DNS、百度 /
  GitHub / Bangumi / 镜像的 HTTPS 连通性，并比较 HTTP Date 与系统时间的差值

## 离线数据

应用内置 `resources/data/offline.json` 与 `resources/data/covers/`（约 6.4 MB）：
240 条热门番组、797 条检索目录、一周时间表与 311 张封面。当所有网络数据源都失败时
（例如主机 DNS 无法解析 `api.kazumi.fyi`），首页、时间表与搜索会自动使用离线快照，
并在页面顶部显示各数据源的错误代码。内置封面会优先用于在线结果，断网也能秒开首页。
重新生成快照：`python3 scripts/fetch_offline_data.py`。
`resources/data/backdrops/` 是热门前 18 条的 1280×720 模糊环境图，用于渐变背景
（生成脚本 `python3 scripts/make_backdrops.py`）。

## 桌面调试构建（可选）

```bash
cmake -S . -B build-desktop -DPLATFORM_DESKTOP=ON -DUSE_SDL2=ON -DUSE_SYSTEM_SDL2=ON \
      -DUSE_VULKAN=OFF -DCMAKE_BUILD_TYPE=Debug
cmake --build build-desktop -j
```

桌面版用于在主机外用 AddressSanitizer 验证界面流程（方向键/回车/ESC，F1/F2=Y/X，F3/F4=LB/RB，F5/F6=L2/R2，小键盘 8/2/4/6=右摇杆）。

## 播放

- 硬解（4K / HDR）、倍速、选集、线路切换、进度条
- 弹幕来自免鉴权公开源：腾讯视频、Bilibili（已废弃需要 AppId 签名的弹弹play 直连）
- **超分辨率**：Anime4K，效率档 / 质量档，片段或计算着色器
- 播放进度自动记录，「我的 → 观看历史」可续播
- **播放器操作**：✕ 进入全屏/暂停继续，○ 返回/退出全屏，△ 全屏进度条，
  L1/R1 快退/快进 10 秒（屏幕中央显示 `-10 秒`/`+10 秒`），聚焦视频板块时有高亮边框
- **全屏快捷轮盘**：全屏按住 L2，右摇杆选择方向后松开执行；默认上 = 开关弹幕、
  下 = 快捷跳过 80 秒、左 = 上一集、右 = 下一集；可在「我的 → 播放设置」自定义四个方向
  与快捷跳过时长
- **缓冲网速**：缓冲时显示实时速度（KB/s）
- **按键提示**：全部使用自绘 PS5 图标（✕ ○ □ △ / L1 R1 L2 R2），不再显示 ABXY
- **播放测试**：「我的 → 播放设置 → 播放测试」播放内置 6 秒 720p 测试视频
  （`assets/media/playtest_h264.mp4`、`playtest_h265.mp4`、`playtest_av1.mp4`，通过选集切换 H.264 / H.265 / AV1）
- **播放加载显示**（我的 → 播放设置 → 加载显示）：
  - **加载过程（调试，默认）**：在视频区域逐行显示解析请求、HTTP 状态与最终播放地址
  - **加载动画**：显示加载动画与当前阶段文字
- **原生播放地址解析**：内置 `media_resolver` 解析 MacCMS `player_aaaa`、hhplayer、vxdev、
  dm.sbdl、xzh 票据及常见 iframe/直链，不再把 HTML 播放页直接交给 mpv
- **加载方式**：详情页打开后立即列出全部播放源，逐条显示「检测中… → 可用/不可用」，
  可用的源才可点击；播放页选集为全屏滚动列表
- **高缩放适配**：150% / 175% / 200% 下页面、设置与浮层均可完整滚动，通知定位正确

## 规则持久化

导入规则时会写入 `rules/<name>.json` 并维护 `rules/index.json`。启动时规则从
「目录列举 + index.json + `cache/rules_catalog.json` 名册」三种来源合并加载，
即使标题沙箱不允许列举目录也能恢复已有规则。

## 代理

「我的 → 网络与代理」可配置 HTTP / SOCKS5 代理（地址、端口、用户名、密码），修改后
立即生效；该页首项为「联网测试」。

## 数据目录

全部数据在 `/data/AnimeS5/`：

```
settings.json     设置
rules/            规则
collect.json      追番
history.json      观看历史
downloads/        下载
cache/            Cookie 与图片缓存
shaders/          超分着色器（从只读资源拷出）
animes5.log       运行日志
```

## 从源码构建

```bash
# 1. 依赖（约 700 MB，全部固定版本并校验）
scripts/ps5/title/fetch_deps.sh

# 2. 模块转换器、静态 SDL2
scripts/ps5/title/build_native_tool.sh
scripts/ps5/title/build_sdl2.sh

# 3. libmpv
PS5_PAYLOAD_SDK=<sdk> scripts/ps5/build_libmpv.sh

# 4. 编译
export PS5_PAYLOAD_SDK=<sdk>
cmake -B cmake-build-ps5 -DCMAKE_BUILD_TYPE=Release -DPLATFORM_PS5=ON -DPS5_NATIVE_TITLE=ON
cmake --build cmake-build-ps5 -j

# 5. 打包成可上传的文件夹
cmake --build cmake-build-ps5 --target AnimeS5.title
```

产物在 `dist/PPSA99505/`。

重新生成图标与封面：`python3 scripts/make_artwork.py --out scripts/ps5/sce_sys`

## 规则引擎自检

```bash
g++ -std=c++17 -O1 -I. -Ithird_party $(pkg-config --cflags libxml-2.0 libcurl) \
    tests/rule_engine_test.cpp src/core/*.cpp src/rule/*.cpp src/api/api.cpp \
    $(pkg-config --libs libxml-2.0 libcurl) -lssl -lcrypto -lpthread -o rule_test
./rule_test
```

177 项检查覆盖规则模型、导入、XPath/API 策略、剧集地址规范化、反爬检测、
JSONPath、搜索筛选、代理与镜像。

离线快照、错误代码与规则目录缓存自检（51 项）：

```bash
g++ -std=c++17 -O1 -I. -Ithird_party $(pkg-config --cflags libxml-2.0 libcurl) \
    tests/offline_data_test.cpp src/core/*.cpp src/rule/*.cpp src/api/api.cpp \
    $(pkg-config --libs libxml-2.0 libcurl) -lssl -lcrypto -lpthread -o offline_test
./offline_test assets
```

## 已知限制

- 沙箱内无法访问 `api.bgm.tv` / `next.bgm.tv`，因此**官方直连接口未经真机验证**；
  镜像接口（`api.kazumi.fyi`）与规则仓库已实测可用。主机上若直连可用，默认走直连。
- 镜像的搜索接口需要签名凭据，本项目未内置；官方搜索不可达时改用本地目录
  （镜像热门目录 + 内置 797 条离线目录）做关键词与筛选匹配，覆盖面有限。
- 文本输入优先使用系统输入法（支持中文）；若系统输入不可用，自动回退到应用内屏幕键盘
  （方向键移动、✕ 确定、○ 取消、□ 清空、△ 删除，含快捷中文词）。
- 视频源站点会变动，规则失效时需在规则管理中更新。
- 播放地址解析已覆盖常见 MacCMS / 播放器解析接口（7sefun、cyfz、DM84、mifun、dalvdm、xzh、
  lzizy、giriGiriLove 等），站点结构变化时以「加载过程（调试）」显示的日志为准。
- 部分站点（AGE 502、Fantuan 403、带验证码的源）属站点侧限制，规则仍可能无法返回结果。

## 目录结构

```
src/core/     HTTP、存储、日志、工具、图片缓存、追番/历史/下载
src/api/      Bangumi、弹弹、规则仓库、trace.moe
src/rule/     规则模型与引擎（XPath + API）
src/player/   mpv 封装、播放地址解析、弹幕、超分
src/ui/       MD3 主题、Shell、五个页面与各浮层
scripts/ps5/  构建链与 sce_sys 资产
tests/        规则引擎自检
dist/         可上传的成品
```

## 致谢与许可

- 规则格式与仓库：[Kazumi](https://github.com/Predidit/Kazumi)、[KazumiRules](https://github.com/Predidit/KazumiRules)
- 界面框架：borealis
- 播放：mpv、FFmpeg
- 超分着色器：Anime4K（bloc97，MIT，见 `assets/shaders/LICENSE`）
- 字体：Adobe 思源黑体（SIL OFL，见 `assets/font/LICENSE.txt`）
- PS5 构建链参考：[wiliwili](https://github.com/carlchina/wiliwili) 的 PS5 移植

本项目仅供学习与个人使用。视频源由用户自行通过规则导入，请遵守当地法律与版权规定。
