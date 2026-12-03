# UWP Microsoft Store 分发与 Package Flight 指南

本文档说明 `wiliwili-plus` 如何参考 [`TNTxiaoluo/DanmuDeck`](https://github.com/TNTxiaoluo/DanmuDeck) 的双轨分发架构，将 **Dev Mode 侧载测试包** 与 **Microsoft Store / Package Flight 商店上传包（`.msixupload`）** 完全分离：

- **Dev Mode 侧载轨道**：由 [`.github/workflows/uwp.yml`](../.github/workflows/uwp.yml) 与 [`platform/uwp/build-ci.ps1`](../platform/uwp/build-ci.ps1) 生成，随 [`.github/workflows/nightly.yml`](../.github/workflows/nightly.yml) 发布 `wiliwili-uwp-X64.zip`（含已签名的测试包、依赖与测试证书），供 Xbox 开发者模式与 Windows 侧载测试。
- **Microsoft Store 商店轨道**：由 [`.github/workflows/uwp-store.yml`](../.github/workflows/uwp-store.yml) 与 [`platform/uwp/build-store-upload.ps1`](../platform/uwp/build-store-upload.ps1) 生成未签名的 `.msixupload` 上传容器（内含 `.msix` 主包与 `.appxsym` 调试符号），交由 Microsoft Store 在认证后统一重签名，用于 **Package Flights（私有测试航班）** 或公开商店提审。

源码仓库绝不提交真实商店关联文件、私钥或已生成的上传容器；所有商店标识都在构建时注入临时暂存清单 `platform/uwp/build-store/staged/Package.appxmanifest`，工作区内受跟踪的 [`platform/uwp/wiliwili-uwp/package.appxManifest`](../platform/uwp/wiliwili-uwp/package.appxManifest) 保持开发标识不变。

---

## 一、Partner Center 产品准备（注意区分 `xbox` CLI 与 `msstore`）

1. **为什么不能用 `xbox` CLI（`github.com/xbox/cli`）管理 UWP 分发？**
   - `xbox` CLI 与 `docs.xbox.com` 面向的是 **GDK 游戏**（`.xvc` / `.msixvc` + `MicrosoftGame.config` + `makepkg upload`），不管理传统 UWP 应用或 `.msixupload` 包，也无法向零售或开发者模式 Xbox 推送 UWP 包。
   - 对 UWP 应用，请使用 Partner Center **Apps and games** 网页工作区，或微软商店官方 CLI [**`msstore`**](https://github.com/microsoft/msstore-cli)。
2. **在 Partner Center 创建 UWP 应用产品**
   - 登录 [Microsoft Partner Center](https://partner.microsoft.com/dashboard) → **Apps and games** → **New product** → 选择 **MSIX or PWA app**（不要选择 Xbox GDK Game）。
   - 保留应用名称（例如 `wiliwili-plus` 或你保留的商店名称）。
   - 在产品左侧导航进入 **Product management** → **Product Identity**，记录以下三个公开标识字段：
     - `Package/Identity/Name`（形如 `12345Publisher.wiliwiliplus`）
     - `Package/Identity/Publisher`（形如 `CN=XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX`）
     - `Package/Properties/PublisherDisplayName`

---

## 二、配置商店标识（本地或 GitHub Actions）

### 方式 A：本地构建（`Package.StoreAssociation.xml`）

复制模板文件并填入上述三个公开字段（该文件已在 `.gitignore` 中排除）：

```powershell
Copy-Item -LiteralPath platform\uwp\Package.StoreAssociation.example.xml -Destination platform\uwp\Package.StoreAssociation.xml
```

编辑 `platform/uwp/Package.StoreAssociation.xml`：

- `<PublisherDisplayName>` ← Partner Center 的 `PublisherDisplayName`
- `<Publisher>` ← Partner Center 的 `Package/Identity/Publisher`
- `<ProductReservedInfo><MainPackageIdentityName>` ← Partner Center 的 `Package/Identity/Name`

### 方式 B：GitHub Actions（仓库 Variables）

在 GitHub 仓库 **Settings → Secrets and variables → Actions → Variables** 中添加三个非敏感仓库变量：

- `UWP_STORE_IDENTITY_NAME`
- `UWP_STORE_PUBLISHER`
- `UWP_STORE_PUBLISHER_DISPLAY_NAME`

---

## 三、生成并校验 `.msixupload` 上传容器

### 版本号规则

Microsoft Store 的 UWP 包版本必须满足 `Major.Minor.Build.0`（第四段固定为 `0`），例如 `1.6.2.0` 或 `1.6.3.0`。

### 在 GitHub Actions 中构建（推荐，无需本地 Windows 环境）

打开仓库 **Actions → UWP Store Upload (x64) → Run workflow**：

- **草稿自测模式（`mode: draft`）**：无需 Partner Center 产品标识，使用开发标识构建未签名 `.msixupload` 并运行全量校验，用于先验证打包、`.appxsym` 符号和资源清单是否健康。产物标记为 `_DEVELOPMENT-IDENTITY-DRAFT`（**禁止提交商店**）。
- **正式商店模式（`mode: store`）**：从仓库 Variables 读取三个 Partner Center 字段，生成可上传至商店的 `wiliwili-plus_<Version>_x64.msixupload`、`.validation.json` 与 `SHA256SUMS`，并上传为 Artifact `wiliwili-uwp-store-x64`（保留 14 天）。

### 在 Windows 本地构建

需要 Windows x64、Visual Studio 2022/2026（UWP C++ 工具与 Windows 10 SDK）、PowerShell 7 与已配置好的 `VCPKG_ROOT`：

```powershell
Set-Location platform\uwp

# 1. 只生成构建计划与暂存清单（不安装依赖、不编译）
.\build-store-upload.ps1 -StoreAssociationPath .\Package.StoreAssociation.xml -Version 1.6.3.0 -PrepareOnly

# 2. 使用正式商店标识构建并校验 .msixupload
.\build-store-upload.ps1 -StoreAssociationPath .\Package.StoreAssociation.xml -Version 1.6.3.0

# 3. 无商店标识时仅验证 StoreUpload 打包流程（草稿模式，禁止提交商店）
.\build-store-upload.ps1 -DevelopmentIdentityDraft -Version 1.6.3.0
```

`build-store-upload.ps1` 构建完成后会自动调用 [`platform/uwp/test-store-upload.ps1`](../platform/uwp/test-store-upload.ps1) 执行只读校验：

- 确认上传容器根级仅包含 1 个 `.msix`/`.appx` 与 1 个 `.appxsym`，不含私钥（`.pfx`/`.p12`/`.key`/`.snk`）、侧载依赖或安装脚本；
- 核对 `AppxManifest.xml` 的 `Identity`、`ProcessorArchitecture=x64`、`DisplayName`、`TargetDeviceFamily`（`Windows.Universal` / `Windows.Xbox`）与 MRT 品牌图标资源；
- 逐块校验 `AppxBlockMap.xml` 64 KiB SHA-256 哈希；
- 确认 `.appxsym` 中包含公开 `.pdb` 调试符号。

输出默认位于 `platform/uwp/artifacts/StoreUpload/`（已由 `.gitignore` 排除）。

---

## 四、受限能力（Restricted Capabilities）说明

当前清单 [`platform/uwp/wiliwili-uwp/package.appxManifest`](../platform/uwp/wiliwili-uwp/package.appxManifest) 声明了两项受限能力：

- `rescap:expandedResources`（Xbox 扩展内存/CPU 资源配额）
- `rescap:hevcPlayback`（Xbox HEVC / 4K 硬件解码路径）

提交 Microsoft Store 时，Partner Center 会在提审阶段要求针对受限能力填写书面说明并经微软审批；如果首次创建 **Package Flight** 或快速验证商店管线时希望先绕开受限能力审批，可在工作流输入 `exclude_capabilities` 或脚本参数 `-ExcludeCapabilities` 中剔除它们：

```powershell
.\build-store-upload.ps1 `
  -StoreAssociationPath .\Package.StoreAssociation.xml `
  -Version 1.6.3.0 `
  -ExcludeCapabilities expandedResources,hevcPlayback
```

在 GitHub Actions `UWP Store Upload (x64)` 中，直接在 `exclude_capabilities` 输入框填写 `expandedResources,hevcPlayback` 即可。

---

## 五、通过 Package Flights（私有测试）或 Microsoft Store 分发

1. **私有内测推荐：Package Flights（包航班）**
   - 在 Partner Center 该产品下进入 **Services → Package flights**（或 **Submissions → Package flights**），新建一个面向 Known User Group（白名单测试邮箱组）的 Flight；
   - 将构建好的 `wiliwili-plus_<Version>_x64.msixupload` 上传到该 Flight 并提交审核；
   - 审核通过并由微软签名后，白名单账号即可在**零售版 Xbox（无需开启 Dev Mode）**与 Windows 的 Microsoft Store 库中直接安装和更新测试包，不会公开出现在商店搜索结果中。
2. **公开商店提交 / CLI 自动化**
   - 可在 Partner Center 网页端上传 `.msixupload` 完成商店上架，或使用微软官方 [`msstore`](https://github.com/microsoft/msstore-cli) CLI（执行 `msstore init` / `msstore publish` 对接你的 Partner Center 应用与 Flight）进行提交与状态查询。
   - **重要提示**：无论是 `build-store-upload.ps1` 还是 GitHub Actions 工作流都**只负责本地生成与校验 `.msixupload`，绝不会自动向商店提交发布**；上传与发布动作始终由维护者显式确认后执行。
