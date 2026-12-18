# AnimeS5 v1.0.5

PS5 一站式追番弹幕平台（稳定性修复版）。基于 ps5-payload-sdk 的 PS5 homebrew，兼容 Kazumi 规则格式。

## 安装

把 `PPSA99505` 整个文件夹传到 `/data/homebrew/`（用 PS5upload 或 FTP）。
PS5upload 会依据 `sce_sys/param.json` 识别为应用文件夹。

**前置条件**：PS5 固件 13.6（公开越狱上限 13.60）、kstuff、ShadowMountPlus 1.7beta6+。

## 功能

- 一级菜单：搜索、推荐、时间表、追番、我的
- MD3 大屏布局：顶部菜单栏 + 中间内容 + 右下角按键提示
- 推荐页为 Bangumi 热度榜，默认启动页，可在设置更改
- 搜索支持排序、标签、星期、季度、评分、排名、NSFW 筛选
- 规则引擎完整兼容 Kazumi：XPath 与 API 双模式、模板变量、分隔符格式、
  播放页模板、反爬检测、剧集地址规范化
- 支持导入 KazumiRules 仓库（四个镜像自动回退）与 kazumi:// 分享链接
- 播放器基于 libmpv：硬解、倍速、选集、线路切换、进度记录
- 弹幕来自弹弹，含屏蔽规则与简繁转换
- Anime4K 超分辨率（效率档 / 质量档）
- HTTP / SOCKS5 代理，bangumi 与 GitHub 镜像
- Material Design 3 主题，7 套种子色

## v1.0.5 修复

- 修复界面完全没有文字与图标：title 沙箱拒绝 access(2)，字体加载器因此跳过全部字体；
  改为直接读取文件，并增加内存兜底加载与字体诊断日志
- 修复 `getDefaultFont()` 缓存无效字体 id 的问题
- 补齐 Material 图标字体；翻译与超分着色器读取不再依赖 stat
- PS5 软件版本同步：`contentVersion` 01.005.000（信息页显示 1.005.000）

## v1.0.4 修复

- 修复进入主界面时的 SIGSEGV：Activity 内容视图为空被 pushActivity 覆盖
- 修复焦点悬空、浮层未捕获焦点/未全屏覆盖、多处 lambda 引用捕获悬空
- 接入 mpv 视频纹理渲染与弹幕叠加绘制
- 页面提示栏按键绑定真实动作；规则管理按焦点行操作

## v1.0.3 修复

- 修复进入窗口创建阶段时的 SIGSEGV（RIP=0）：原生 title 无法加载动态 libvulkan，
  改用 ps5-opengl 的 OpenGL 后端（静态 linkPS5OpenGL.a），不再导入 Vulkan 符号

## v1.0.2 修复

- 修复启动崩溃：PS5 不允许枚举只读资源目录，翻译加载改为枚举失败时按文件名读取
- 日志逐行刷盘，崩溃时也能保留启动日志；数据目录不可写时回退到 `/download0/AnimeS5`
- 超分着色器改用内置文件清单，不再依赖目录枚举
- 启动阶段写入进度标记，未捕获异常终止前写入日志

## v1.0.1 修复

- 后台线程改为经主线程调度更新 UI（`brls::sync`）
- 页面/浮层销毁时置位生命周期标记
- 卡片复用无封面条目时清空旧封面

## 已验证

- 规则引擎自检 175 项全部通过
- 真实站点端到端搜索与章节解析通过（dalvdm / moonci / zakoway 正常，
  LMM / mutefun 正确识别验证码）
- native title 签名 `integrity: valid`
- 图标 512×512；封面 3840×2160 BC7，解码往返误差 0.25/255

## 需真机确认

- 官方 `api.bgm.tv` / `next.bgm.tv` 在构建环境内不可达，直连接口未实测
- 播放与弹幕渲染未在主机上运行
- 关键词搜索固定走官方接口（镜像搜索需签名凭据，未内置）

## 附件

- `AnimeS5-PS5-v1.0.5.zip` — 可直接上传的应用文件夹（解压得 `PPSA99505/`）
