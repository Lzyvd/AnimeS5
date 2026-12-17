# AnimeS5 v1.0.1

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

## v1.0.1 修复

- 后台线程改为经主线程调度更新 UI（`brls::sync`），消除真机随机崩溃风险
- 页面/浮层销毁时置位生命周期标记，防止异步回调访问已释放对象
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

- `AnimeS5-PS5-v1.0.1.zip` — 可直接上传的应用文件夹（解压得 `PPSA99505/`）
