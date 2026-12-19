# VoiceStick 网站

[English](README.md) · 简体中文

官网基于 Vue 和 Vite，也提供 Sparkle/WinSparkle 更新源。网站通过 vue-i18n 提供英文和简体中文，优先使用用户在网站上选过的语言。首次访问时，浏览器首选语言为中文就显示中文，其余情况默认英文。

- [官网](https://78.github.io/voicestick/)
- [macOS、Windows 和 Linux 客户端更新源](https://78.github.io/voicestick/appcast.xml)

## SF32 A3 交互展示

官网导航中的 **SF32 A3** 打开 [3D 展示页](public/a3/index.html)。启动开发服务器后，访问 `/voicestick/a3/index.html`。页面随官网一同构建和部署，资源使用相对路径。整机默认每 14 秒旋转一周，启用减少动态效果时保持静止。点击「360°」可暂停或继续，拖动可手动旋转。在「视角」中可直看两侧按键、正背面和机身两端。链接支持 `?spin=1`、`?spin=0` 以及 `?angle=left`、`?angle=right`、`?angle=front`、`?angle=rear`、`?angle=usb`、`?angle=mic`。旋转和拆解需要 WebGL 2 与 DecompressionStream。走线视图按需加载四张顶视图。

`public/a3/assembly.js` 保存模型分组和顶点数，`mesh.bin` 保存压缩网格，`front.png` 和 `rear.png` 保存两面纹理。更新时请一并修改 `a3/index.html` 中的资源版本参数，以免混用旧缓存。拆解页的「右侧键」可模拟 SW4（C110293）的 0.10 mm 空程和 0.20 mm 推头行程。R11 电路板搭配 S3.8 双托板上盖、封闭侧孔和 23 × 19.5 × 6 mm 横放电池。麦克风端有两个固定挂钩，USB-C 端有两个弹扣。拆解页可查看上盖内侧、内部两颗 M2×3 螺丝及两侧按钮。用 `?view=1&detail=4` 查看马达托板。两侧键均为一体件。先从内部装入两键，再向外轻掰右壁避让板边，落板后松开。两键均外凸 1.20 mm，1.00 mm 仅供外观对比。用 `?view=1&detail=7` 观察左键的 0.10 mm 空程和 1.50 mm 拨动行程，用 `?view=1&detail=3` 观察右键按压。勾选「显示外壳」查看合缝，取消勾选查看内部运动。橙色按压位置与蓝色托板为示意着色，实际手感仍需试装验证。板面阻焊开窗、丝印和四层铜图来自 R11 Gerber。四层走线图显示全部 205 个过孔，含沿天线净空区和馈线布置的 13 个地孔。切换 PCB 顶底面会翻转视角，四层走线始终从顶面看。预设配色统一使用不透明上盖，材质仅供预览。硬件改版时应同步核对模型、纹理、图层与主题缩略图。 「上盖内侧」用蓝色标出右侧取消键的两条挡筋。挡筋到挡翼的间隙为 0.45 mm，直按到底时剩 0.15 mm。 S3.8 上下壳已填平电源拨钮往 USB-C 方向的旧线槽。该处侧壁厚 1.46 mm，四个定位耳的单边设计预压各为 0.04 mm。

## 发布流程

1. 首次发布时生成 Sparkle 密钥，私钥须保存在 Git 仓库外。

   ```bash
   cd desktop/macos
   swift package resolve
   find .build -name generate_keys -type f -perm -111 -print -quit
   .build/artifacts/sparkle/Sparkle/bin/generate_keys --account voicestick
   ```

2. 构建发布版时传入公钥。

   ```bash
   SPARKLE_PUBLIC_ED_KEY="..." scripts/build-macos.sh --release
   ```

3. 运行 `scripts/make-dmg.sh` 生成 DMG。
4. 将 `build/VoiceStick-<version>.dmg` 和 `build/VoiceStick-<version>.zip` 上传到对应的 GitHub Release（`v<version>`）。
5. 更新 `website/public/appcast.xml`。将 `url` 设为 ZIP 的发布地址，`sparkle:edSignature` 取自 `build/VoiceStick-<version>.signature`，`length` 使用 `wc -c build/VoiceStick-<version>.zip` 得到的字节数。

官网分别从已发布的 GitHub Releases 中选择最新的 macOS DMG、Windows MSI 和 Linux amd64 Debian 包。网页烧录工具读取所选板子的 manifest，通过其 `merged_url` 下载固件。线上使用 Pages 上的 manifest，本地构建默认使用 OSS 上的 manifest。

## 本地开发和构建

```bash
cd website
npm install
npm run dev
```

在同一目录运行 `npm run build` 生成 `dist/`，供 GitHub Pages 部署。其中包含 `appcast.xml` 和各板子的 `firmwares/<board>/latest/manifest.json`。部署流程从 OSS 复制 manifest，固件镜像 URL 指向 OSS。

## GitHub Actions

- `.github/workflows/release.yml` 可通过发布标签或手动触发，将带版本号的固件和 manifest 发布到 OSS 和 GitHub Releases。联合发布也会发布已签名的 macOS 应用，随后触发 Pages 部署。
- `.github/workflows/release-windows.yml` 可通过 `windows-v*` 标签或手动触发，通过网络 SafeNet 签名服务签名应用和 MSI，发布为非最新的 GitHub Release，随后触发 Pages 部署。
- `.github/workflows/deploy-website.yml` 在 main 的网站文件变更或发布后运行，也可手动触发。它根据最新的 macOS ZIP 和签名、Windows MSI、Linux Debian 包及其 SHA-256 生成共享更新源，复制 OTA manifest 后部署官网。各平台可以使用不同的发布版本。

发布构建需要以下仓库 secrets：

```text
SPARKLE_PUBLIC_ED_KEY
SPARKLE_PRIVATE_ED_KEY
MACOS_CERTIFICATE_P12
MACOS_CERTIFICATE_PASSWORD
APPLE_ID
APPLE_TEAM_ID
APPLE_APP_SPECIFIC_PASSWORD
WINDOWS_SIGNER_URL
WINDOWS_SIGNER_PIN
```
