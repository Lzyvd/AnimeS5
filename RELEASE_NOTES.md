# AnimeS5 v1.0.10

本次更新只包含以下内容：

## 修复

- **修复联网后多处崩溃（根因：zstd 解压）**：主机版 libcurl 会声明支持 zstd，gh-proxy.org、
  dm84.top、sbdl.cc、acgfta.com、cyfz 剧集接口等 Cloudflare 站点返回 `Content-Encoding: zstd`，
  解压时崩溃。现固定使用 `gzip, deflate` 协商，不再触发 zstd。修复的问题包括：
  - 规则仓库选「直连 GitHub」后回退镜像时崩溃（GitCode 正常）
  - 点击「联网测试」崩溃
  - 打开番剧详情、点击播放源加载剧集时崩溃
- **规则重启后消失**：新增 `rules/index.json` 与缓存目录名册回退，加载时合并「目录列举 + 索引 +
  规则目录缓存」并去重；之前已导入的规则文件升级后也会自动恢复显示。加载日志会打印
  `listed / candidates / unreadable` 计数，目录访问失败会记录 errno
- **播放源显示不全**：
  - 规则搜索改为每规则一个并行任务（不再嵌套占用线程池），请求超时收紧到 12 秒；
    源列表下方显示未返回结果的规则及原因
  - **相对 XPath 修复**：`searchName/searchResult/chapterResult` 的 `//` 现在按 Kazumi 语义
    相对当前列表/线路节点求值（libxml2 此前当作文档根，取到 logo 或空白）。7sefun、mifun、xzh
    恢复搜索与章节，DM84 重复结果与章节 URL 错误一并修复
  - 修复 POST 表单关键词二次编码、`episodePage` query 参数未编码；HTTP 状态码不再被通用错误覆盖
- 初始化 libxml2 线程安全与 curl 全局初始化，避免并行解析竞争；PS5 硬解失败自动回退软解

## 新内容

- **界面缩放档位**：100% / 125%（默认）/ 150% / 175% / 200%（移除 114%，旧设置自动迁移）
- **高缩放适配**：详情页整体可滚动、剧集按钮列数自适应；屏幕键盘兜底布局可滚动
- **播放测试**：我的 → 播放设置 → 播放测试，播放内置 6 秒 H.264/AAC 测试视频，验证解码与渲染

## 版本

- PS5 软件版本 `01.010.000`（显示 1.010.000）

## 安装

解压 `AnimeS5-PS5-v1.0.10.zip`，将 `PPSA99505` 文件夹用 PS5upload 上传到 `/data/homebrew/`。
