# AnimeS5 v1.0.5

修复界面没有文字、没有图标的问题（所有文字宽度为 0，只剩胶囊背景）。

## 修复

- **字体不加载**：PS5 title 沙箱会拒绝 `access(2)`，borealis 的字体加载器以 `access`
  做存在性检查，导致中文正文字体与按键图标字体全部未加载，所有文字测量宽度为 0。
  现在改为直接 `fopen` 读取文件；主程序另加字体自检：若平台加载器未装入字体，
  直接读取 `/app0/resources/font/...`（失败时再试相对路径与原始 `open/read`）并经
  `loadFontFromMemory` 装入，同时注册 emoji/图标回退字体，并把每个字体的结果写入日志
- **默认字体缓存**：`Application::getDefaultFont()` 此前把首次查询结果缓存在函数内静态变量，
  若查询发生在字体加载前会永久返回无效字体；改为每次实时查询
- **Material 图标字体**：补齐 `resources/material/MaterialIcons-Regular.ttf`
  （此前 borealis 内置控件所需的图标字体缺失）
- **翻译探测**：改用 `ifstream` 直接打开文件判断存在，不再依赖 `stat`
- **超分着色器**：去掉对 `stat` 的存在性判断，直接读取着色器文件，读不到时才告警

## 版本同步

- `sce_sys/param.json` 的 `contentVersion` 从 `01.000.000` 改为 `01.005.000`
  （PS5 主界面「信息」里显示的软件版本随之变为 1.005.000），`masterVersion` 同步为 `01.05`

## 验证

- 规则引擎自检 175 项全部通过
- PS5 交叉编译通过，native title 签名 `integrity: valid`

---

# AnimeS5 v1.0.4

修复进入主界面时的崩溃，并补上视频与弹幕渲染。

## 修复

- **进入主界面崩溃（SIGSEGV）**：`brls::Activity()` 默认构造时 `createContentView()`
  为空，`pushActivity()` 又会重新 `setContentView(null)`，随后 `nullptr->setParentActivity()`
  写入 `0x5a8` 崩溃。改为 `new brls::Activity(shell)` 传入内容视图
- **焦点悬空**：视图销毁时 `giveFocus(nullptr)` 实际不会清空 `currentFocus`（只接受非空目标），
  新增 `forgetFocus()` 并在析构时清除；运行循环每帧检测空焦点并恢复到顶层浮层/当前页/当前菜单
- **浮层输入与布局**：浮层改为绝对定位覆盖全屏，打开时捕获焦点；关闭后恢复焦点
- **回调生命周期**：筛选面板、规则编辑器的 `draft` 从栈变量改为共享所有权；
  详情页线路回调不再引用 `renderChapters` 的参数；删除子视图改为延迟释放
- **规则管理**：Y/X 按当前焦点所在行操作，重建后恢复焦点
- **页面按键**：提示栏中的 Y/X/LB/RB 绑定真实动作，焦点在菜单栏时同样可用
- **视频渲染**：接入 mpv OpenGL 渲染到离屏纹理并经 nanovg 绘制；修正 mpv GL 解析器上下文
- **弹幕渲染**：按播放时间布局弹幕并叠加在画面上；历史进度在关闭/切集时正确保存
- **日志**：镜像到 stderr，可在 title 日志中看到；数据目录不可写时回退 `/download0/AnimeS5`

## 验证

- 规则引擎自检 175 项全部通过
- PS5 交叉编译通过，native title 签名 `integrity: valid`

---

# AnimeS5 v1.0.3

修复进入 `createWindow` 时的 SIGSEGV（RIP=0）。

## 修复

- **Vulkan 空指针崩溃**：原生 title 无法加载动态 `libvulkan.so`，Vulkan 函数导入槽位为 0，
  第一次 `vkCreateInstance` 即跳转到 0。改用 ps5-opengl 的 OpenGL 4.5 后端
  （静态 `libPS5OpenGL.a` 随 title 链接），不再导入任何 Vulkan 符号
- `CMakeLists.txt` 的 `USE_VULKAN` 默认值改为 `OFF`

## 验证

- 新 eboot 的 `imports.txt` 中 Vulkan 符号为 0
- PS5 交叉编译通过，native title 签名 `integrity: valid`

---

# AnimeS5 v1.0.2

修复启动即崩溃的问题。

## 修复

- **启动崩溃（SIGABRT）**：PS5 禁止枚举只读资源目录（`/app0/resources/i18n/en-US`
  返回 `Operation not permitted`），borealis 的翻译加载在目录遍历时抛出未捕获异常。
  现在枚举失败时改为按内置文件名逐个读取翻译文件
- **日志不落盘**：日志改为逐行刷新，崩溃前也能看到完整启动日志；
  日志文件无法打开时会在 stderr 输出原因
- **数据目录回退**：`/data` 不可写时自动改用 `/download0/AnimeS5`
- **超分着色器**：只读资源目录无法枚举时，按内置的 Anime4K 文件清单复制
- **诊断增强**：启动各阶段写入 title 进度标记，未捕获异常终止前写入日志

## 验证

- 规则引擎自检 175 项全部通过
- PS5 交叉编译通过，native title 签名 `integrity: valid`

---

# AnimeS5 v1.0.1

稳定性修复版。

## 修复

- **主线程安全**：后台线程（番剧/搜索/时间表加载、规则搜索与章节解析、弹幕拉取、
  封面下载、规则仓库更新、Bangumi 同步、mpv 播放进度回调）不再直接操作 UI 控件，
  统一经 `brls::sync` 投递到主线程，避免真机上随机崩溃
- **生命周期**：各页面、详情浮层、播放浮层、设置浮层与番剧卡片在销毁时置位
  `alive` 标记，异步回调不再访问已释放对象
- **卡片复用**：换用无封面条目时清空旧封面，避免残留上一张图

## 验证

- 规则引擎自检 175 项全部通过
- PS5 交叉编译通过，native title 签名 `integrity: valid`

---

# AnimeS5 v1.0.0

首个可上传 PS5 的版本。

## 已实现

- **一级菜单**：搜索、推荐、时间表、追番、我的（顶部菜单栏 + 中间内容 + 右下角按键提示）
- **推荐**：Bangumi 热度榜，默认启动页，可在设置更改
- **搜索**：关键词 + 筛选（排序/标签/星期/季度/评分/排名/NSFW）
- **时间表**：每日放送，可切换季度
- **追番**：本地收藏五态分组，可与 Bangumi 双向同步
- **规则引擎**：完整兼容 Kazumi 规则（XPath + API 两种模式、模板变量、
  分隔符格式、播放页模板、反爬检测、剧集地址规范化、规则校验）
- **规则仓库**：KazumiRules 索引与规则下载，四个镜像自动回退，支持自定义仓库
- **导入**：规则 JSON、JSON 数组、`kazumi://` 分享链接（base64/URL-safe/带空白）
- **播放器**：libmpv 封装，硬解、倍速、选集、线路切换、进度记录
- **弹幕**：弹弹匹配与拉取，轨道分配、屏蔽规则、简繁转换、时间偏移
- **超分辨率**：Anime4K 效率档/质量档，片段与计算着色器
- **网络**：HTTP/SOCKS5 代理、Cookie 持久化、番剧/规则/图片三类加速
- **主题**：Material Design 3，7 套种子色，深浅模式
- **其他**：下载管理、观看历史、日志页、以图搜番接口

## 验证

- 规则引擎自检 175 项全部通过
- 真实站点端到端：dalvdm / moonci / zakoway 搜索与章节解析正常；
  LMM / mutefun 正确识别验证码
- PS5 交叉编译通过，native title 签名 `integrity: valid`
- 图标 512×512，封面 3840×2160 BC7（往返误差 0.25/255）

## 未验证（需真机）

- 官方 `api.bgm.tv` / `next.bgm.tv` 在沙箱内不可达，直连接口未实测
- 视频播放与弹幕渲染未在主机上运行
- 关键词搜索固定走官方接口（镜像搜索需签名凭据，未内置）
