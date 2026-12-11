# 大众ID.4-3001固件 把音乐播放器歌同步投送的HUD

大众 ID.4 ICAS3 3001 的实车验证项目。车机通过本机媒体接口读取 CarPlay 播放文字，用 HUDR 矩形帧在 AR HUD 上显示歌词。车机运行时无需 Mac。

| 目录 | 内容 |
| --- | --- |
| [docs](docs/) | 实车验证 Markdown、歌词数据接口和自启部署记录 |
| [boot](boot/) | 实车使用的启动脚本、systemd 配置和文件哈希 |
| [bin](bin/) | 实车验证的 ARM64 歌词程序、HUD 绘制库及透明欢迎图 |
| [src](src/) | 对应源码、字库生成工具和 Mac 调试脚本 |
| [versions/2026-12-11](versions/2026-12-11/) | 本地验证的新版歌词程序，缩小字号并过滤纯音乐提示，尚待实车确认位置 |

## 复现部署资源

原车的 AR Creator 副本由车主匹配的原厂程序生成。将自己的固件副本作为输入，工具会核对原文件与产物的 SHA-256。

```sh
sh tools/make-ar-copy.sh ./AR_Creator ./AR_Creator_realcar_keep_welcome_brightness
```

中文字库由 macOS 上的字体生成，输出格式为 HLAT。用与原车部署相符的字体环境生成后，根据实际文件核对部署清单。

```sh
swift src/lyric_atlas.swift hud_glyphs.hlat
```

实车运行目录、观察方法和恢复方式见 [车机自启部署记录](docs/车机自启部署记录.md)。本仓库用于查阅和复现实验资料。首次验证请在驻车状态检查歌词、车速及导航提示。其他固件和硬件版本尚未验证。
