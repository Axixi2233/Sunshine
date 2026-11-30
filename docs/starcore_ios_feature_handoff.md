# StarCore 1.3.0 接入交接 · 星光 iOS

基线日期为 2026-11-30。本文面向 `moonlight-ios`（星光）的实现者，目标是与现有 Windows StarCore 主机互通。主机源码参考 `sunshine@75b3d8c8` 及本地 1.3.0 构建，Android 参考 `moonlight-android@317095e2`，iOS 入口定位基于 `moonlight-ios@f70ab98`。下文分别标明现有协议和建议的 iOS 实现。验收矩阵需要在 iOS 真机上执行。

## 1. 接入概览

| 功能 | 入口 | 主机侧条件 |
| --- | --- | --- |
| 扫码配对 | 添加主机 → 扫码配对，扫 PC 管理页「PIN 码配对」生成的 `scpair1:` 二维码 | 客户端可达主机局域网地址，管理页允许局域网访问 |
| 远程游玩 | 已配对主机 → 远程游玩，扫或粘贴 `mpr1:` 邀请 | 已有 GameStream 配对，PC 启用远程游玩且包含 Tailcat 运行库 |
| 文件传输 | 串流游戏菜单 → 文件传输 | 文件传输已启用，客户端拥有正在运行的串流 |
| 剪切板 | 串流游戏菜单 → 两个手动方向操作 | 客户端拥有正在运行的串流，Windows 交互桌面的剪切板可用 |

建议依次实现 **扫码配对 → 共用的配对 HTTPS 请求层 → 剪切板与文件传输 → Tailcat 远程游玩**。尾项接通后，再用远程游玩路径回归文件传输和剪切板。已有 PIN 配对的主机可以直接开发和验证中间两项。

### 端口与身份

设 `P` 为 StarCore 配置的 GameStream base port，默认 `47989`。

| 通道 | 端口或偏移 | 用途 |
| --- | --- | --- |
| GameStream HTTP | TCP `P`，默认 `47989` | 发现及既有 GameStream 流程 |
| GameStream HTTPS | TCP `P-5`，默认 `47984`，优先使用已确定的 `HttpsPort` | 已配对请求、`/serverinfo`、`/applist`、`/launch`、`/resume`、文件和剪切板 |
| StarCore Web 管理 HTTPS | TCP `P+1`，默认 `47990` | 管理员页面和局域网扫码兑换，见第 2 节 |
| RTSP | TCP `P+21`，默认 `48010` | 串流建立，保留 `sessionUrl0` 的 RTSP 方案及路径 |
| 媒体与控制 | UDP `P+9` 视频、`P+10` 控制、`P+11` 音频、`P+12` 麦克风上行 | 远程桥接需要 TCP/UDP 两种转发 |
| 远程游玩管理 | Tailcat 内 TCP `1` | `bind`、`status`，与 Windows Web 管理端口独立 |

- **主机 UUID** 取 GameStream `/serverinfo` 返回的 XML `<uniqueid>`，用于主机数据库及 Tailcat 绑定中的 `host`。
- **客户端 GameStream ID** 是请求查询参数 `uniqueid`。文件和剪切板请求使用本次 `/launch` 或 `/resume` 的同一个值，以及同一张客户端 TLS 证书。主机按二者匹配运行中的串流。Android 另带随机请求 `uuid` 和可选 `clientname`，扩展授权依据仍是 `uniqueid` 与证书。
- **GameStream TLS 身份** 复用当前客户端证书及私钥和每台主机已保存的证书 DER。iOS 基线的 `HttpManager.m` 已有客户端 `SecIdentity`、主机证书比较和端口解析。新增扩展请求沿用这些材料，限定在配对 HTTPS 上执行，证书不匹配或服务端重定向时终止请求。分别处理连接错误和协议错误。
- **Tailcat 设备身份** 是另一套密钥和授权。把绑定数据按主机 UUID 单独存放，标明不可随普通设置导出。解绑远程游玩后，既有 GameStream 配对仍可使用。

## 2. 局域网扫码配对

### StarCore 协议

PC 端在管理页「PIN 码配对」选择局域网地址后生成二维码。`GET /api/pairing/qr/addresses` 和 `POST /api/pairing/qr` 是管理员侧接口，由 WebUI 调用。二维码生成借用随包提供的 `libtailcat.dll` 编码功能，独立于远程游玩开关。二维码有效期 **120 秒**，生成新码会替换旧码，一次成功注册会消耗当前码。

扫码内容是 `scpair1:` 后直接跟 JSON，无额外 Base64 层。以下值是占位示例。

~~~~text
scpair1:{"host":"192.168.1.20","port":47989,"fingerprint":"<64 位十六进制>","token":"<64 位十六进制>"}
~~~~

| 字段 | 含义 |
| --- | --- |
| `host` | 数字局域网 IP，IPv6 用 URL 构造器处理方括号 |
| `port` | GameStream base port，Android 校验范围为 `1019...65514` |
| `fingerprint` | 主机叶证书 DER 的 SHA-256，32 字节的十六进制编码 |
| `token` | 32 字节随机值的十六进制编码，签名时保留原始大小写 |

参考 Android 的 `QrPairing.isLanAddress` 验证数字地址及允许的网段。兑换地址由扫码数据计算，始终为 `https://<host>:<port+1>/api/pairing/qr/redeem`，由 iOS 直接连接局域网主机。主机也会独立检查来源网络。

1. 在本次二维码兑换专用的 TLS 会话中获取主机叶证书 DER，核对 SHA-256 和证书有效期。只有校验成功才接受该连接和保存证书。校验失败时取消请求，禁止重定向。该接口使用一次性邀请及签名，无需 WebUI 用户名和密码。
2. 用 **当前 GameStream 客户端私钥** 对下列字节签名。RSA 使用 SHA-256 with RSA PKCS#1 v1.5，现有身份为 ECDSA 时使用 SHA-256 with ECDSA 的 ASN.1 DER 签名。签名编码为十六进制。下面两行之间只有一个 LF，末尾无换行。可复用 iOS 的 `CryptoManager.signData:withKey:` 和既有证书。
3. 向兑换地址发送 `Content-Type: application/json` 的 POST。请求体仅包含以下四个字符串字段。
4. 收到 HTTP 200 且 `{"status":true}` 后，使用刚刚通过指纹校验的主机证书和已注册的客户端 TLS 身份，请求 `https://<host>:<port-5>/serverinfo?uniqueid=<client-id>`。检查 HTTP 和 XML 的成功状态、有效的主机 `uniqueid` 及 `PairStatus=1`，再按 UUID 合并或保存主机、直连地址和证书。对既有主机保留用户选定的首选地址，避免并发发现任务用旧数据覆盖新证书。

~~~~text
StarCore QR pairing v1
<token>
~~~~

| 请求字段 | 值 |
| --- | --- |
| `token` | 二维码里的原始 token 字符串 |
| `certificate` | 当前 GameStream 客户端 X.509 证书的 PEM 文本 |
| `proof` | 上述签名的十六进制文本 |
| `name` | 用户可辨识的设备名，去掉控制字符，UTF-8 最多 128 字节 |

主机限制 JSON 请求体最多 8192 字节，PEM 最多 4096 字节，proof 十六进制文本最多 1024 字符。失败响应带 `status:false` 和 `error`。常见情况包括 `400 invalid_request`、`403 local_only`、`403 invalid_invite` 和 `403 registration_failed`。过期、已使用和签名核验失败都可能表现为 `invalid_invite`。如果成功响应丢失或后续确认出错，先尝试用已经验证的主机证书和当前客户端身份确认 `serverinfo`。仍无法确认时提示用户重新生成二维码。

### iOS 接入要点

- 放在现有添加主机面板，保留手动输入路径。使用 AVFoundation 读取 QR 类型，并配置 `NSCameraUsageDescription`。星光已声明 `NSLocalNetworkUsageDescription`，应在前台处理首次局域网访问授权及拒绝后的指引。 [Apple 局域网隐私说明](https://developer.apple.com/documentation/technotes/tn3179-understanding-local-network-privacy)
- 复用 `TemporaryHost`、`DataManager` 及现有主机列表更新。二维码里的地址用于初始连接，主机身份以随后验过的 `serverinfo` 为准。
- **已有回归案例**。StarCore 返回成功后，Android 曾从 HTTP 客户端返回的空证书列表取第一项，造成崩溃。实现应在 TLS 验证回调中保留通过指纹校验的叶证书 DER，成功后复用该 DER，再确认和保存主机。取消、弹窗退出和重复扫描都应终止本次任务并忽略晚到回调。

## 3. 远程游玩

### 绑定和管理协议

PC 在「远程游玩」中生成邀请，允许扫码与粘贴。邀请为 `mpr1:<64 位小写十六进制 token>:<tc... Tailcat 地址>`，有效期 **5 分钟**。自定义 DERP 地图较大时二维码可能生成失败，保留粘贴入口。此流程要求 iOS 已有对应主机的 GameStream 配对，可以来自 PIN 或第 2 节。

1. 首次绑定用 `tc_key_generate` 生成 Tailcat 设备身份。保存待绑定的私钥以便重试。已有绑定重新绑定时继续使用当前设备私钥。
2. 以邀请中的地址建立 Tailcat client，配置形如 `{"address":"<tc...>","key":"<private_key>"}`。使用 `tc_client_dial` 打开 Tailcat 内 TCP `1`，发送一个 UTF-8 JSON 对象。主机使用 JSON decoder 读取对象，请求无长度前缀，末尾 LF 可选。主机回复一个以 LF 结束的 UTF-8 JSON 对象。
3. `status=bound` 后原子保存 **回复里的** `address`、`base` 和这次的私钥，以 GameStream 主机 UUID 为索引，清理待绑定数据。同一个未过期邀请可由相同设备身份重试，便于处理绑定回复丢失。
4. 每次从远程入口启动时，用已保存配置打开 TCP `1` 做 `status` 检查，再进入远程应用列表或串流。只有明确收到 `revoked` 才标记已撤销。超时、网络断开和休眠恢复属于可恢复连接失败，保留绑定。PC 撤销后会关闭该设备的转发连接，重新绑定使用新邀请。iOS 的本地解绑只清除远程绑定。

~~~~text
{"op":"bind","host":"<GameStream 主机 UUID>","token":"<invite token>","name":"<设备名>"}
{"status":"bound","address":"<tc...>","base":47989}
{"op":"status","host":"<GameStream 主机 UUID>"}
{"status":"bound","base":47989}
~~~~

错误状态包括 `wrong_host`、`invalid_invite`、`invalid_device`、`unavailable`、`revoked`。Host UUID 不匹配时提示换对应主机。管理通道在主机侧有 5 秒 I/O 截止时间及 4096 字节读取限制，应给客户端 dial/read/write 设置有界超时及取消路径。`/api/remote-play` 是 PC Web 管理接口，移动端日常绑定只使用上述 Tailcat 通道。

### 串流桥接

- Android 在 App 进程内用 `127.0.0.1` 建立转发。需要路由第 1 节中 TCP `P-5/P/P+21` 与 UDP `P+9/P+10/P+11/P+12`，管理端口 `P+1` 无需转发。Tailcat 接受的 base port 为 `1029...65514`，Windows 使用配置值。首版可按 Android 使用本地同端口方案。若 iOS 改用不同本地端口，HTTP、RTSP 和 common-c 从协商中获得的 UDP 端口都要映射一致。
- 使用会话临时路由将应用列表、封面、启动、恢复、RTSP、控制、音视频和配对扩展请求送往桥。保留原来的主机记录、GameStream TLS 客户端身份和主机证书。尾端的 `sessionUrl0` 或地址发现返回的地址需验证能通过本地代理使用，避免把 Windows 侧回环地址或主机的 LAN/WAN 地址写入本地主机记录。
- 首版仅从用户明确选中的「远程游玩」入口启用桥。应用列表与串流间传递同一个桥所有权，退回应用列表时按需重新建桥。为每轮连接使用独立的生命周期标识，取消旧读写并释放监听器、连接和 Tailcat client，避免返回后端口占用和旧回调覆盖新会话。避免在主线程执行阻塞的 C ABI 调用。
- Tailcat UDP 写入上限 **1232 字节**，逐包转发并验证边界。iOS 即使连接目标是回环，也应使用远程串流模式及 Android 同样的 **1024 字节视频包配置**。验证音频、控制和可选麦克风通道的实际包大小。Tailcat 路径下关闭 USB/IP。
- 路径发现有界执行。P2P 探测未在启动窗口完成时可以使用 DERP 继续，并在运行时刷新路径显示。StarCore 远程游玩默认开启。修改自定义 DERP 地址时，PC 保存并重启后需要重新生成邀请和绑定。 [StarCore DERP 配置](remote_play_derp.md)

### iOS 构建与 C ABI

StarCore 打包使用 Tailcat 固定提交 `b9491c13c63925af4119aca70bd21b1691ff3d5b`，该源码的 `go.mod` 指定 Go `1.27.4`。在 macOS 上用 Xcode 和 iOS SDK，从该提交的 `swift/` 执行 `make xcframework` 生成 `CTailcat.xcframework`，含 iOS arm64 与模拟器切片。以固定提交下的 `cmd/libtailcat/tailcat.h` 为准。Swift 封装文档主要覆盖 TCP，GameStream 必须验证并接入 C ABI 的 `TC_UDP`。

**最低系统版本是首个需要确认的决策。** 星光基线部署目标为 iOS 15。该 Tailcat 提交的 Swift Package 和 iOS clang wrapper 以 **iOS 17** 为基线。先在 Mac 上验证 iOS 15 兼容构建与真实设备运行，再决定是否调整项目最低版本或采用能维持旧系统构建的受支持集成方式。仅在界面使用 `#available` 无法证明链接后的 App 可在 iOS 15 启动。此项完成前，可单独交付局域网扫码、文件与剪切板。

- 建议的桥接 API 为 `tc_abi_version`、`tc_key_generate`、`tc_client_new`、`tc_client_dial`、`tc_conn_read/write`、`tc_client_disco_ping`、`tc_token_new/cancel`、`tc_close` 和 `tc_free`。
- 处理 TCP 短读、短写、EOF 及阻塞取消。调用返回有效字节数与错误时，先处理已返回的字节。Go 分配的字符串由 `tc_free` 释放，连接与取消 token 用 `tc_close` 释放。
- 邀请、Tailcat 地址及私钥按秘密处理。推荐用设备本地、不可同步的 Keychain 持久化绑定或其敏感字段。调试记录只输出阶段、错误类别和直连或中继状态。

## 4. 文件传输

### 接口

所有操作发往 **配对后的 GameStream HTTPS** `/file-transfer`，带 `uniqueid` 和 `action`。用 URL 查询项分别编码 `path`、`name` 等，避免手工拼接中文、空格、`#`、`+` 和百分号。数值在查询中用无符号十进制，客户端以 64 位整数维护大小和偏移。每次最多传 **128 KiB**。POST 采用 `application/octet-stream`，成功的非下载操作返回 JSON。可选 `trace` 为小写 UUID，建议同一个传输任务复用它以关联主机与客户端日志。

| 方法和 `action` | 参数及请求体 | 成功响应 |
| --- | --- | --- |
| GET `info` | 无附加参数 | `{receive_path, shares:[{id,name}]}` |
| GET `list` | `share`、`path`、`offset`。根目录用空 `path` 和 `offset=0` | `{entries:[{name,path,directory,size,version,modified}], next}` |
| GET `read` | `share`、`path`、`size`、`version`、`offset` | HTTP 200 + 二进制数据 |
| POST `begin` | `id`、`name`、`size`，空 body | HTTP 200 + `{}` |
| POST `write` | `id`、`offset`，body 为 1 到 131072 字节 | HTTP 200 + `{}` |
| POST `finish` | `id`，空 body | HTTP 200 + `{name}`，主机最终保存的文件名 |
| POST `abort` | `id`，空 body | HTTP 200 + `{}` |

- `shares[].id` 视为主机给出的不透明目录 ID。配置的快捷目录在列表前面，随后是主机可用的本地盘符。路径从 `entries[].path` 直接取值，是 share 内的相对路径。文件使用 `size` 字节数，`modified` 是 Unix 毫秒，`version` 是源文件时间标识字符串，原样带回。翻页以 `next` 为准，`null` 表示结束。服务器每次最多扫描 100 个目录项，过滤后可以返回少于 100 条。
- 下载从 0 开始，每块长度应等于 `min(131072, size - offset)`。验证长度并成功写入本地后再前移偏移。0 字节文件也走一次 `read` 以验证源文件。在可恢复的网络中断后，用相同的主机、share、path、size 和 version 从已完成偏移重新读取，先检查本地临时文件长度等于偏移。源文件改动时重新列目录选择文件。手动取消按 Android 行为删除临时文件。可先在当前队列的失败重试中支持断点续传，跨 App 重启恢复需要另行设计持久化及再授权。
- 上传顺序为 begin → 串行 write → finish。`id` 由客户端生成，每次上传尝试用新的 UUID。偏移必须等于主机已写字节数。0 字节可直接 begin → finish。每张客户端证书只保留一个正在上传的任务，且新 begin 会移除前一个任务，队列应串行。主机全局最多 16 个正在上传的任务，会清理超过 5 分钟不活跃的任务。失败时尽力 abort。首版上传重试从头开始，避免在响应丢失时盲目重复 write 或 finish。重名由 PC 在 finish 时分配新名字并返回结果。
- 返回错误通常是 `{"error":"..."}`，常见为 `403 disabled/no_stream`、`400 invalid_file/invalid_request`、`404 missing_upload`、`409 busy`、`500 storage_unavailable`。旧 Sunshine 未识别路径时可能返回 GameStream XML 状态，即使 HTTP 层为 200。兼容解析 HTTP 与 XML 状态。对没有业务错误码的 404、405、501 可按 Android 显示升级引导。明确收到 `missing_upload` 时提示重试上传。
- Android 对成功读取限制为 128 KiB，成功的其他响应限制为 512 KiB，错误体限制为 16 KiB。读失败可以有限重试同一偏移并使用新连接。上传与 Windows 剪切板写入都有副作用，保持显式重试。

### iOS 交互

在现有游戏菜单套用星光样式。上传用系统文件选择器多选，下载浏览支持目录进入、返回、多选和提交。列表显示进行中、已下载、已上传，记录支持折叠、数量与清空，成功项显示完成日期时间及可得的大小。PC 存放位置使用主机返回的 `receive_path`，默认是 Windows 桌面用户的「下载/StarCore」。手机位置显示实际的 App 下载目录或用户选择的文件提供方目录。清空记录只操作历史记录。

iOS 先将下载写到应用沙盒临时文件，校验完成后再移动或导出到用户目标。对于文件提供方的选择结果，持有安全作用域直到读取完毕，或先暂存到沙盒。使用有界内存和文件句柄，退出串流时取消本次任务。专门的图片和视频入口可以后续接入。 [Apple 文档选择器](https://developer.apple.com/documentation/uikit/uidocumentpickerviewcontroller) · [Apple 文件夹访问说明](https://developer.apple.com/documentation/uikit/providing-access-to-directories)

## 5. 剪切板

复用当前串流的配对 HTTPS 层，请求 `/clipboard?uniqueid=<client-id>`。

| 操作 | 请求 | 成功 |
| --- | --- | --- |
| 从 PC 复制到 iPhone | GET，无 body | HTTP 200 + `text/plain; charset=utf-8` |
| 发送 iPhone 剪切板到 PC | POST，`Content-Type: text/plain; charset=utf-8`，纯文本 UTF-8 body | HTTP 204，无 body |

两方向最多 **65536 字节**，仅支持非空、无 NUL 的有效 UTF-8 纯文本。主机上传方向规范到 Windows CRLF，下载方向规范到 LF。保留用户原有空格和末尾换行。失败码包括 `403 clipboard_session_unavailable`、`409 clipboard_empty/clipboard_busy`、`400 clipboard_invalid_text`、`413 clipboard_too_large`、`503 clipboard_unavailable`。

菜单提供两个手动入口，用户点按后才获取或设置剪切板。在 iOS 16+ 可用 `UIPasteControl` 提供系统认可的用户粘贴动作，iOS 15 保持兼容交互。PC → 手机只在请求仍属于当前会话且明确成功后写入 `UIPasteboard`。切换主机或退出时忽略迟到的响应。旧主机的功能提示可链接 StarCore 产品页。 [Apple UIPasteControl](https://developer.apple.com/documentation/uikit/uipastecontrol) · [StarCore 产品页](https://www.axixi.top/products/starcore)

## 6. iOS 开发入口与源码索引

| 模块 | StarCore 主机 | Android 已实现 | 星光 iOS 接入入口 |
| --- | --- | --- | --- |
| 扫码配对 | `src/confighttp.cpp` 的 `createPairingQr/redeemPairingQr`，`src/nvhttp.cpp` 的 `register_qr_client`，`src/qr_pairing.h` | `nvstream/http/QrPairing.java`，`preferences/AddComputerManually.java`，`utils/RemotePlayScanner.java`，`computers/ComputerManagerService.java` | `Limelight/ViewControllers/MainFrameAddHostSheetHostingBridge.swift`，`MainFrameViewController.m`，`Limelight/Network/PairManager.m`，`Limelight/Crypto/CryptoManager.m`，`Limelight/Database/TemporaryHost.h` |
| 远程游玩 | `src/remote_play.h`，`tools/tailcat/managed.go`、`managed_api.go`、`host.go` | `utils/RemotePlayBinding.java`，`RemotePlaySetup.java`，`nvstream/RemotePlayBridge.java`，`nvstream/jni/TailcatNative.java` | 主机操作面板 `MainFrameHostActionSheetHostingBridge.swift`，`Limelight/Stream/StreamManager.m`、`StreamConfiguration.h`、`Connection.m`，以及 `moonlight-common/moonlight-common-c` |
| 文件传输 | `src/nvhttp.cpp` 的 `client_file_service`，`src/file_transfer.{h,cpp}` | `nvstream/http/NvHTTP.java`，`utils/FileTransferQueue.java`，`ui/gamemenu/GameFileTransferFragment.java`、`GameFileBrowserFragment.java` | `Limelight/Network/HttpManager.m`，`Limelight/ViewControllers/StreamFrameViewController.m`、`StreamActionSheetHostingBridge.swift` |
| 剪切板 | `src/nvhttp.cpp` 的 `client_clipboard`，`src/platform/windows/clipboard.{h,cpp}`，`src/stream.cpp` 的 `owns_display_session` | `nvstream/http/NvHTTP.java`，`Game.java` 的剪切板回调 | 同上，复用当前会话的身份与路由 |

Android 表内路径相对于 `app/src/main/java/com/limelight/`。星光当前 `HttpManager.m` 使用既有的 GameStream 客户端 ID。首版保持与启动请求一致，若之后改成每设备唯一 ID，应同时更新启动、恢复和所有扩展调用。三类网络上下文建议分开持有，即二维码临时 TLS、已配对 GameStream HTTPS、Tailcat 连接与转发。已经保存的 GameStream 主机证书应在同主机的直连和 Tailcat 路径复用。

## 7. 真机验收

| 范围 | 最少覆盖 |
| --- | --- |
| 扫码 | 同一 Wi-Fi 成功添加并进入应用列表，保留原有 PIN 流程。自定义 base port。过期码、已用码、错码、证书不匹配、相机和局域网权限被拒绝。主机确认失败时客户端不写入新记录。 |
| 剪切板 | 双向中文、Emoji、多行和尾部换行。空文本、非文本、64 KiB 边界、Windows 剪切板占用。退出串流或切主机时不应用旧回复。 |
| 文件 | 中文和特殊字符文件名、目录分页、系统文件多选、0 字节与大文件、同名上传、传输中取消、下载断网按偏移重试、源文件改动。主机禁用、旧 Sunshine、非本客户端拥有的串流。 |
| 远程游玩 | 手机热点或蜂窝与 PC 不在同一网段，验证应用列表与启动、音视频和控制；分别验证 P2P、DERP 和自定义 base port。退出串流后再次连接、后台恢复、主机撤销后按新邀请码重绑。 |
| 组合与回归 | 分别在 LAN 和 Tailcat 串流中测试文件、剪切板、退出回收。普通 IP/PIN 添加和普通直连保留原有行为。 |

PC 日志可定位 `[QR_PAIRING]`、`[REMOTE_PLAY]`、`[FILE_TRANSFER]`、`[CLIPBOARD]`。iOS 建议导出同名阶段、耗时、HTTP 或协议错误码，以及文件传输的 `trace` 和偏移。请求正文、邀请与密钥、文件路径和剪切板正文不写入可导出日志。

Windows 1.3.0 已做解包启动和扫码流程冒烟，Android 是现有行为参照。Mac 上的 XCFramework 构建、iOS 最低系统兼容性及上表真机组合由接手方验证。 [Tailcat 构建与集成说明](../tools/tailcat/README.md)
