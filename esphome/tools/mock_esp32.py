#!/usr/bin/env python3
"""假的车库门 ESP32：接口照着 ESPHome 2026.12.2 做，货到之前先用它开发 dashboard。

    python3 mock_esp32.py              # http://127.0.0.1:8080  账号 garage / test
    python3 mock_esp32.py --fast       # 门动得快一点

制造故障（真的 ESP32 没有这些地址）：
    curl -X POST http://127.0.0.1:8080/mock/jam        下次开门卡住
    curl -X POST http://127.0.0.1:8080/mock/obstacle   下次关门遇阻退回
    curl -X POST http://127.0.0.1:8080/mock/remote_b   有人按了遥控 B（关门）
    curl -X POST http://127.0.0.1:8080/mock/reset      恢复到关好的状态
"""
import argparse
import base64
import hmac
import json
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import unquote, urlsplit

STATUS_TEXT = {
    "closed": "已关好", "open": "已全开", "stopped": "停在半路", "unlocking": "正在开锁",
    "opening": "正在开门", "closing": "正在关门",
}
EVENT_TEXT = {
    "none": "正常",
    "refused_direction": "方向不对或不确定，没有执行。按另一个方向，或在门旁边按 D",
    "did_not_move": "门没有动，检查锁舌和开门机",
    "reversed": "门中途退回，可能碰到了东西",
    "remote_close_disabled": "没有开放远程关门，请在现场用遥控器关",
}


class MockDoor:
    def __init__(self, speed, can_close):
        self.cond = threading.Condition()
        self.speed, self.can_close = speed, can_close
        self.version = 0
        self.reset()

    def reset(self):
        with self.cond:
            self.pos, self.status, self.event = 0.0, "closed", "none"
            self.since, self.next_dir = time.monotonic(), "open"
            self.jam = self.obstacle = False
            self._changed()

    def _changed(self):
        self.version += 1
        self.cond.notify_all()

    def _set(self, status, event=None):
        self.status, self.since = status, time.monotonic()
        if event is not None:
            self.event = event
        self._changed()

    def command(self, name):
        with self.cond:
            s = self.status
            if name == "stop":
                if s == "unlocking":
                    self._set("closed" if self.pos == 0 else "stopped", "none")
                elif s in ("opening", "closing"):
                    self.next_dir = "close" if s == "opening" else "open"
                    self._set("stopped", "none")
            elif name == "open":
                if s == "closing":
                    self.command("stop")
                elif s in ("closed", "stopped"):
                    if self.next_dir != "open":
                        self._set(s, "refused_direction")
                    else:
                        self._set("unlocking", "none")
            elif name == "close":
                if not self.can_close:
                    self._set(s, "remote_close_disabled") if s not in ("unlocking", "opening", "closing") \
                        else self._event_only("remote_close_disabled")
                else:
                    self.local_close()

    def _event_only(self, event):
        self.event = event
        self._changed()

    def local_close(self):
        with self.cond:
            if self.status in ("opening", "unlocking"):
                self.command("stop")
            elif self.status in ("open", "stopped"):
                if self.next_dir != "close":
                    self._set(self.status, "refused_direction")
                else:
                    self._set("closing", "none")

    def loop(self):
        last = time.monotonic()
        while True:
            time.sleep(0.05)
            now = time.monotonic()
            dt, last = (now - last) * self.speed, now
            with self.cond:
                age = (now - self.since) * self.speed
                if self.status == "unlocking" and age > 0.5:
                    self._set("opening")
                elif self.status == "opening":
                    if self.jam:
                        if age > 5:
                            self.jam, self.next_dir = False, "open"
                            self._set("closed", "did_not_move")
                    elif age > 0.8:
                        self.pos = min(1.0, self.pos + dt / 14)
                        if self.pos >= 1:
                            self.next_dir = "close"
                            self._set("open")
                elif self.status == "closing" and age > 0.8:
                    if self.obstacle and self.pos < 0.5:
                        self.pos, self.obstacle, self.next_dir = 1.0, False, "close"
                        self._set("open", "reversed")
                        continue
                    self.pos = max(0.0, self.pos - dt / 14)
                    if self.pos <= 0:
                        self.next_dir = "open"
                        self._set("closed")

    def entities(self):
        def text(name, value):
            return {"id": f"text_sensor/{name}", "value": value, "state": value}

        def binary(name, on):
            return {"id": f"binary_sensor/{name}", "value": on, "state": "ON" if on else "OFF"}

        with self.cond:
            shut = self.status in ("closed", "unlocking") and self.pos == 0
            op = {"opening": "OPENING", "closing": "CLOSING"}.get(self.status, "IDLE")
            return {
                "cover/door": {"id": "cover/door", "value": 0 if shut else 1,
                               "state": "CLOSED" if shut else "OPEN", "current_operation": op},
                "text_sensor/status": text("status", self.status),
                "text_sensor/status_text": text("status_text", STATUS_TEXT[self.status]),
                "text_sensor/event": text("event", self.event),
                "text_sensor/event_text": text("event_text", EVENT_TEXT[self.event]),
                "binary_sensor/closed_sensor": binary("closed_sensor", self.pos < 0.015),
                "binary_sensor/open_sensor": binary("open_sensor", self.pos > 0.985),
            }


def make_handler(door, expected_auth):
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def reply(self, code, body=b"", ctype="text/plain", extra=()):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            for k, v in extra:
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def authorized(self):
            if hmac.compare_digest(self.headers.get("Authorization", ""), expected_auth):
                return True
            self.reply(401, extra=[("WWW-Authenticate", 'Basic realm="Login Required"')])
            return False

        def path_key(self):
            return unquote(urlsplit(self.path).path).strip("/")

        def do_GET(self):
            if not self.authorized():
                return
            key = self.path_key()
            if key == "events":
                return self.stream()
            entity = door.entities().get(key)
            if entity is None:
                return self.reply(404)
            self.reply(200, json.dumps(entity, ensure_ascii=False).encode(), "application/json")

        def do_POST(self):
            length = self.headers.get("Content-Length")
            self.rfile.read(int(length or 0))
            key = self.path_key()
            if key.startswith("mock/"):
                what = key[5:]
                if what == "reset":
                    door.reset()
                elif what in ("jam", "obstacle"):
                    setattr(door, what, True)
                elif what == "remote_b":
                    door.local_close()
                else:
                    return self.reply(404)
                return self.reply(200)
            if length is None:  # 真的 ESP32 也会拒绝，这里照做，免得到货后才发现
                self.close_connection = True
                return self.reply(411, "POST 要带 Content-Length: 0（curl 加上 -d ''）\n".encode())
            if not self.authorized():
                return
            if key in ("cover/door/open", "cover/door/stop", "cover/door/close"):
                door.command(key.rsplit("/", 1)[1])
                return self.reply(200)
            self.reply(404)

        def stream(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            self.close_connection = True
            started = time.monotonic()
            sent, version = {}, -1

            # 和真的 ESP32 一样：换行是 \r\n，一连上先发一条 ping
            def send(event, data, retry=None):
                head = f"retry: {retry}\r\nid: {int(time.monotonic() * 1000) % 2**32}\r\n" if retry else ""
                chunk = f"{head}event: {event}\r\ndata: {json.dumps(data, ensure_ascii=False)}\r\n\r\n".encode()
                self.wfile.write(f"{len(chunk):x}\r\n".encode() + chunk + b"\r\n")
                self.wfile.flush()

            def uptime():
                return int(time.monotonic() - started)

            try:
                send("ping", {"title": "车库门（模拟）", "comment": "", "ota": False, "log": False, "lang": "en",
                              "uptime": uptime()}, 30000)
                last_ping = time.monotonic()
                while True:
                    for key, entity in door.entities().items():
                        if sent.get(key) != entity:
                            sent[key] = entity
                            send("state", entity)
                    if time.monotonic() - last_ping >= 10:
                        send("ping", {"uptime": uptime()}, 30000)
                        last_ping = time.monotonic()
                    with door.cond:
                        if door.version == version:
                            door.cond.wait(1)
                        version = door.version
            except OSError:
                pass

        def log_message(self, fmt, *args):
            print(f"{self.command} {self.path} -> {args[1] if len(args) > 1 else ''}")

    return Handler


def main():
    p = argparse.ArgumentParser(description="假的车库门 ESP32")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, default=8080)
    p.add_argument("--username", default="garage")
    p.add_argument("--password", default="test")
    p.add_argument("--fast", action="store_true", help="门动得快 5 倍")
    p.add_argument("--allow-close", action="store_true", help="相当于 phone_can_close = true")
    a = p.parse_args()
    door = MockDoor(5 if a.fast else 1, a.allow_close)
    threading.Thread(target=door.loop, daemon=True).start()
    auth = "Basic " + base64.b64encode(f"{a.username}:{a.password}".encode()).decode()
    print(f"http://{a.host}:{a.port}  账号 {a.username} / {a.password}", flush=True)
    server = ThreadingHTTPServer((a.host, a.port), make_handler(door, auth))
    server.daemon_threads = True
    server.serve_forever()


if __name__ == "__main__":
    main()
