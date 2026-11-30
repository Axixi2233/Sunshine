# 自建 DERP 中继

StarCore 星核通过 Tailcat 建立远程游玩连接。DERP 协助两端尝试 P2P 直连。直连失败时，DERP 转发端到端加密的串流流量。留空即可使用 Tailcat 默认中继。频繁走中继且带宽或延迟达不到需求时，可部署离两端较近的中继。[Tailcat 官方说明](https://github.com/tailscale/tailcat#bring-your-own-derp-relay)

## 1. 在公网服务器上部署 derper

准备一台有公网可达 IP 的 Linux 服务器，把 `relay.example.com` 的 DNS 记录指向它。只有在服务器确实能通过 IPv6 访问时才发布 AAAA 记录。云防火墙和系统防火墙都需要放行 TCP 443（DERP）、UDP 3478（STUN）以及 TCP 80（用于此示例的自动证书申请）。

在服务器上使用当前 Go 工具链构建并启动 `derper`。下面的域名需要替换成自己的域名。确认能运行后，可通过 systemd 托管进程并持久化证书目录。

```bash
go install tailscale.com/cmd/derper@latest
"$(go env GOPATH)/bin/derper" -hostname relay.example.com -a :443 -http-port 80 -stun-port 3478 -certmode letsencrypt
```

让域名直接指向中继，普通 HTTP 反代或 CDN 代理可能拦截 DERP 的协议切换。这里的 `derper` 以公网中继方式运行，开放后可能产生其他流量。生产部署请监控带宽并配置适合 Tailcat 设备的中继准入策略。Tailscale 的 `-verify-clients` 依赖本地 tailscaled 和 tailnet 成员身份。[derper 部署和诊断文档](https://github.com/tailscale/tailscale/tree/main/cmd/derper#guide-to-running-cmdderper)

## 2. 发布 DERP Map JSON

把下面内容保存为 `derpmap.json`，其中 `HostName` 换成中继的 TLS 域名。保持区域 ID 与条目中的 `RegionID` 一致。

```json
{
  "Regions": {
    "901": {
      "RegionID": 901,
      "RegionCode": "private",
      "RegionName": "Private DERP",
      "Nodes": [
        {
          "Name": "private-1",
          "RegionID": 901,
          "HostName": "relay.example.com",
          "DERPPort": 443,
          "STUNPort": 3478
        }
      ]
    }
  }
}
```

把文件放到 StarCore 能访问的 HTTPS 静态站点，例如 `https://config.example.com/derpmap.json`。打开这个 URL 时应直接返回 JSON，使用浏览器下载页或需要登录的网站地址会导致读取失败。[DERP Map 字段定义](https://github.com/tailscale/tailscale/blob/main/tailcfg/derpmap.go)

## 3. 在 StarCore 应用并验证

1. 在 **远程游玩 → 高级网络设置** 填入 `derpmap.json` 的完整 URL。点 **检测** 可确认星核能读取配置文件以及文件中包含中继节点。点 **保存并重启** 时会重新检测新地址，检测失败会保留原配置。留空可切回默认中继。
2. 用新的邀请让客户端 **重新绑定**。客户端保存了绑定时的中继信息，切换或清空中继配置后需要更新这份信息。
3. 用平板切换到另一个网络后串流。在完整性能信息中，**P2P** 表示直连。如果这次走了 **中继**，核对显示的服务器地址或区域是否是你部署的中继。

生成邀请失败时，从 StarCore 所在电脑确认配置 URL 返回有效 JSON，再检查中继域名解析、证书和端口。二维码无法显示时，可复制邀请到客户端粘贴。
