# 对接说明：dashboard ↔ 车库门 ESP32

ESP32 自带一个网页接口（ESPHome `web_server`，按 2026.12.2 版的源码核对）。请求都要带 HTTP Basic 账号密码，即 `secrets.yaml` 里的 `web_username` / `web_password`。

**必须由 dashboard 的后端去请求 ESP32**，浏览器只跟后端说话：

- 这个账号等于车库门钥匙，不能出现在网页代码里
- 密码是明文传的，只能在家里内网走。在外面用手机时，走 Tailscale 连到 dashboard
- 不要把 ESP32 的 80 端口映射到公网
- dashboard 的开门接口必须要求登录，并且只接受 POST，防止误点链接或跨站请求把门打开

## 发指令

| 请求 | 作用 |
|---|---|
| `POST /cover/door/open` | 先开锁再开门。正在关门时会先停住，要再发一次才开 |
| `POST /cover/door/stop` | 停。门没动时没有反应 |
| `POST /cover/door/close` | 默认**不执行**，见下面 |

POST 不用正文，但**必须带 `Content-Length: 0`**，否则返回 411。多数 HTTP 库会自动加；`curl` 不会，要写 `-d ''`。

**返回 200 只表示收到了，不表示门动了。** 发完等约半秒，主动读一次 `status` 和 `event`。只等推送不够：同一种拒绝连续出现两次时，内容没变，不会再推一次。

默认配置不允许网络关门：`close` 也会返回 200，但 `event` 变成 `remote_close_disabled`，门不动。

不要自动重试 `open`。超时后先读一次 `status` 再决定。

## 读状态

`GET /text_sensor/status`，返回：

```json
{"id": "text_sensor/status", "value": "closed", "state": "closed"}
```

取 `value`。可能多出别的字段，忽略即可。

| 地址 | 内容 |
|---|---|
| `/text_sensor/status` | 门的状态代码，见下表 |
| `/text_sensor/status_text` | 同上，中文 |
| `/text_sensor/event` | 上一次指令的结果代码，见下表 |
| `/text_sensor/event_text` | 同上，中文 |
| `/binary_sensor/closed_sensor` | 全关门磁，`value` 是 true / false |
| `/binary_sensor/open_sensor` | 全开门磁 |

### status

| 值 | 意思 |
|---|---|
| `closed` / `open` | 已关好 / 已全开 |
| `unlocking` | 正在开锁，约半秒 |
| `opening` / `closing` | 正在开 / 正在关 |
| `moving` | 在动但方向不确定（现场按了 D） |
| `stopped` | 停在半路 |
| `sensor_error` | 两个门磁同时触发，去检查 |

### event

| 值 | 意思 | 建议推送到手机 |
|---|---|---|
| `none` | 正常 | |
| `refused_direction` | 开门机下一步会往反方向走，没有执行 | |
| `refused_busy` | 刚到位，等一两秒 | |
| `refused_lock_hot` | 电磁锁在降温，等几秒 | |
| `refused_sensor` | 门磁异常，没有执行 | |
| `remote_close_disabled` | 没开放网络关门 | |
| `did_not_move` | 发了指令，门没动 | 是 |
| `travel_timeout` | 没按时到位 | 是 |
| `reversed` | 中途退回，可能碰到东西 | 是 |
| `unexpected_move` | 没有指令，门却离开了关闭位置 | **是，可能有人撬门** |

## 实时更新

`GET /events` 是 SSE 长连接。刚连上时发一遍全部状态，之后有变化才发：

```
event: state
data: {"id":"text_sensor/status","value":"opening","state":"opening"}
```

- 按 `id` 区分是哪一项
- 刚连上时会先来一条 `ping`，之后每 10 秒一条。**超过 30 秒什么都没收到，就当作断线**
- 换行是 `\r\n`。请用现成的 SSE 库，不要自己按 `\n\n` 切
- 其他类型的事件忽略即可

后端只开**一条**连接，再分发给各个浏览器，ESP32 撑不住很多连接。断线后等几秒重连（ESP32 会用 `retry` 建议 30 秒，太久的话在 SSE 库里改短）；连不上时页面要显示"离线"，不要继续显示旧状态。

## 货到之前：用模拟器开发

只需要 Python 3，不用装别的：

```
python3 tools/mock_esp32.py --fast
curl -u garage:test http://127.0.0.1:8080/text_sensor/status
curl -u garage:test -d '' http://127.0.0.1:8080/cover/door/open
curl -u garage:test -N http://127.0.0.1:8080/events
```

它还能制造卡住、遇阻等故障，用法见文件开头。模拟器只模仿接口和大致流程，真正的控制逻辑以 `garage_door_logic.h` 为准。
把 ESP32 的地址、账号、密码写成 dashboard 的环境变量，到货后换掉就行。
