# Atom 完整包更新

GitHub Actions 用 Go 1.23 或更高版本在 Linux amd64 上构建独立的 `allplay-updater`。只依赖 Go 标准库。普通 CMake 本地开发构建默认不带该程序，CI 完整包均包含它。

## 发布配置

发布者离线生成并保管专用 Ed25519 密钥。将 PEM 私钥放入仓库 Actions Secret `ALLPLAY_UPDATE_SIGNING_KEY`，将 32 字节原始公钥的小写十六进制字符串放入 Actions Variable `ALLPLAY_UPDATE_PUBLIC_KEY`。请勿将私钥放入源码、构建缓存或安装包。

```sh
umask 077
openssl genpkey -algorithm ED25519 -out update-signing.pem
openssl pkey -in update-signing.pem -pubout -outform DER | tail -c 32 | xxd -p -c 64
```

1. 配置公钥后，首次手动安装带公钥的完整包。未配置公钥时普通构建仍可使用，更新服务会拒绝运行。配置公钥但签名密钥缺失或不匹配时，签名步骤失败。
2. 主分支的正常发布包含体验版签名清单和完整包。客户端只访问与构建目标对应的清单及同名 .sig 签名。2026.2.11 使用 `update.json`，200.11 使用 `update-2026.26.200.11.json`。编译 200.11 时以 `-X main.firmware=2026.26.200.11` 指定固件。不向车机分发 GitHub 凭据。
3. 在 main 上手动运行 Build Atom，勾选 stable 并填写 notes。工作流在两份完整包通过检查后复核 main 和已发布包的内容，分别核对两份完整包并生成各自的稳定版签名清单，更新 `allplay-stable` 预发布条目。该条目只用作固定下载地址，不作为 Latest。两附件更新期间若读到不匹配的清单与签名，客户端拒绝安装。
4. 版本排序使用 Build Atom 工作流的 run number。保留工作流计数和旧版密钥。更换信任公钥需要重新分发受信任的初始包。回退通过本地已验证的备份完成。

## 下载源与国内加速回退

为解决国内车机直连 `github.com:443` 超时问题，更新器默认按顺序尝试内置的 HTTPS GitHub 加速前缀（`https://gh-proxy.org/`、`https://gh-proxy.com/`、`https://ghproxy.net/`），最后自动回退直连 `https://github.com/`：

- 每个源均设有独立连接/响应头超时（连接与 TLS 8 秒，响应头 10 秒），超时、返回非 200、重定向越界、签名不匹配或哈希不匹配时自动切换下一源。
- **不放宽任何安全校验**：无论从哪个源下载，清单均必须通过内置公钥的 Ed25519 验签，完整包均必须通过清单内的精确大小和 SHA-256 校验。
- 可通过环境变量 `ALLPLAY_UPDATE_MIRRORS` 覆盖源列表（英文逗号分隔的 HTTPS 前缀，未显式包含 `direct` 时自动在末尾追加直连回退；设为 `direct` 可仅直连 GitHub），无需重新编译即可换源。

## 安装与恢复

启动脚本调用升级器。运行目录必须是受信任的真实目录。若存在持久安装，检查自启动脚本及两处的升级器、接收器、显示端和后台程序是否一致。未知安装布局不自动迁移。安装前重新检查来源、车况、接收器和界面心跳，以及 QtCar 加载的三个库的 Build ID。只解包与自身固件匹配的 Atom full 包，并校验大小、SHA-256、文件名、类型与权限。

工作目录为目标目录旁的 `.allplay-updates/`。保留 96 MiB 以上可用空间，安装时与 RootSSH 共用目录锁。仅在支持 renameat2 交换目录的文件系统上切换。切换前写入 pending，下一次启动核对新旧文件摘要，观察接收器、界面、后台套接字和 QtCar 插件。150 秒内未连续通过 15 秒检查则交换回原目录并忽略失败构建。恢复的是磁盘副本，须再次按原方式启动。若新版本连启动脚本或升级器都无法运行，需人工恢复备份。

在 Linux x86-64 的 updater 目录执行 `CGO_ENABLED=0 go test ./...` 运行离线测试。在包含公钥文件 public、签名清单、签名和完整包的 /dist 目录准备好后，设置 CHECK_PACKAGE=1 可额外验证打包结果。
