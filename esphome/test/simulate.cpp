// 在电脑上模拟开门机、门、电磁锁和门磁，检查控制逻辑
#include <cstdio>
#include <functional>
#include <string>
#include "../garage_door_logic.h"
using namespace garage;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { printf("    FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

// 模拟的现场：单按钮开门机 + 斜面锁舌
struct World {
  Door door;
  uint32_t now = 1000;
  double pos = 0;             // 0 = 关好，1 = 全开
  double full_travel_ms = 14000;
  uint32_t motor_delay = 800; // 开门机收到按钮后多久才动
  int motion = 0;             // -1 关，0 停，1 开
  int last_motion = -1;
  uint32_t motion_since = 0;
  bool prev_btn = false;
  bool closed_wire_ok = true, lock_stuck = false, opener_dead = false, locks_fitted = true;
  double obstacle = -1;       // 关门经过这个位置时遇阻反弹
  int pulses = 0;
  uint32_t strain_ms = 0;     // 锁着的时候电机硬拉了多久
  uint32_t lock_on_since = 0, lock_longest = 0;
  bool prev_lock = false;

  bool closed_sensor() const { return closed_wire_ok && pos < 0.015; }
  bool open_sensor() const { return pos > 0.985; }

  void step_ms(uint32_t dt = 20) {
    now += dt;
    door.tick(now, closed_sensor(), open_sensor());
    const bool btn = door.opener_output(), lk = door.lock_output();
    if (lk && !prev_lock) lock_on_since = now;
    if (lk && now - lock_on_since > lock_longest) lock_longest = now - lock_on_since;
    prev_lock = lk;
    if (btn && !prev_btn) {
      pulses++;
      if (!opener_dead) {
        if (motion) { last_motion = motion; motion = 0; }
        else {
          motion = pos <= 0 ? 1 : pos >= 1 ? -1 : -last_motion;
          motion_since = now;
        }
      }
    }
    prev_btn = btn;
    if (motion && now - motion_since >= motor_delay) {
      // 锁舌在锁扣里（门几乎关着）并且没缩回：门拉不动
      const bool latched = locks_fitted && pos < 0.005 && (!lk || lock_stuck);
      if (motion > 0 && latched) {
        strain_ms += dt;
        if (strain_ms > 1500) { last_motion = motion; motion = 0; }  // 开门机自己的力限位
      } else {
        pos += motion * double(dt) / full_travel_ms;
        if (motion < 0 && obstacle >= 0 && pos <= obstacle) { motion = 1; motion_since = now; obstacle = -1; }
        if (pos >= 1) { pos = 1; last_motion = 1; motion = 0; }
        if (pos <= 0) { pos = 0; last_motion = -1; motion = 0; }
      }
    }
  }
  void run(uint32_t ms) { for (uint32_t t = 0; t < ms; t += 20) step_ms(); }
  void a() { door.open(now); }
  void b() { door.close(now); }
  void c() { door.stop(now); }
  void d() { door.step(now); }
};

static void test(const char *name, const std::function<void()> &f) {
  const int before = failures;
  f();
  printf("%s %s\n", failures == before ? "ok  " : "FAIL", name);
}

int main() {
  test("开门、关门完整一轮，电机从不硬拉锁着的门", [] {
    World w; w.run(2000);
    w.a(); w.run(20000);
    CHECK(w.pos == 1); CHECK(w.door.at_open()); CHECK(w.pulses == 1); CHECK(w.strain_ms == 0);
    CHECK(!w.door.lock_output()); CHECK(w.door.event() == Event::NONE);
    w.b(); w.run(20000);
    CHECK(w.pos == 0); CHECK(w.pulses == 2); CHECK(w.strain_ms == 0);
  });

  test("对照：锁只通电 1 秒会重新锁住，电机硬拉", [] {
    World w; w.door.cfg.lock_max_ms = 1000; w.run(2000);
    w.a(); w.run(10000);
    CHECK(w.strain_ms > 0); CHECK(w.pos == 0);
    CHECK(w.door.event() == Event::DID_NOT_MOVE);
  });

  test("开门机反应慢（3 秒才动）也能开", [] {
    World w; w.motor_delay = 3000; w.run(2000);
    w.a(); w.run(25000);
    CHECK(w.pos == 1); CHECK(w.strain_ms == 0); CHECK(w.lock_longest < 8000);
  });

  test("锁舌卡住：报故障、断电、不补发脉冲", [] {
    World w; w.lock_stuck = true; w.run(2000);
    w.a(); w.run(15000);
    CHECK(w.pulses == 1); CHECK(!w.door.lock_output());
    CHECK(w.door.event() == Event::DID_NOT_MOVE); CHECK(w.lock_longest <= 8000);
  });

  test("开门机没反应：锁按时断电", [] {
    World w; w.opener_dead = true; w.run(2000);
    w.a(); w.run(15000);
    CHECK(w.door.event() == Event::DID_NOT_MOVE); CHECK(w.lock_longest <= 8000);
  });

  test("一直狂按 A，锁单次通电不超过 8 秒", [] {
    World w; w.opener_dead = true; w.run(2000);
    for (int i = 0; i < 600; i++) { w.a(); w.run(200); }
    CHECK(w.lock_longest <= 8000);
  });

  test("门没动时按 C，绝不启动门", [] {
    World w; w.run(2000); w.c(); w.run(3000);
    CHECK(w.pulses == 0);
    w.a(); w.run(20000); const int n = w.pulses;
    w.c(); w.run(3000); CHECK(w.pulses == n); CHECK(w.pos == 1);
  });

  test("开锁阶段按 C：直接取消，电机不启动", [] {
    World w; w.run(2000); w.a(); w.run(200); w.c(); w.run(5000);
    CHECK(w.pulses == 0); CHECK(!w.door.lock_output()); CHECK(w.pos == 0);
  });

  test("关门途中按 C 停住，再按 A 退回全开", [] {
    World w; w.run(2000); w.a(); w.run(20000); w.b(); w.run(6000);
    w.c(); w.run(1500); const double p = w.pos;
    CHECK(p > 0.1 && p < 0.9); w.run(1000); CHECK(w.pos == p);
    w.a(); w.run(20000); CHECK(w.pos == 1);
  });

  test("关门途中按 A：先停住，不会继续关", [] {
    World w; w.run(2000); w.a(); w.run(20000); w.b(); w.run(6000);
    w.a(); w.run(1500); const double p = w.pos; w.run(1000); CHECK(w.pos == p);
    w.a(); w.run(20000); CHECK(w.pos == 1);
  });

  test("开门途中停住后按 A：会往反方向走，所以拒绝", [] {
    World w; w.run(2000); w.a(); w.run(7000); w.c(); w.run(1500);
    const double p = w.pos; const int n = w.pulses;
    w.a(); w.run(3000);
    CHECK(w.pos == p); CHECK(w.pulses == n); CHECK(w.door.event() == Event::REFUSED_DIRECTION);
    w.b(); w.run(20000); CHECK(w.pos == 0);
  });

  test("刚启动就按 C：脉冲间隔不够也不会丢", [] {
    World w; w.run(2000); w.a(); w.run(20000); w.b(); w.run(200); w.c(); w.run(4000);
    CHECK(w.motion == 0); CHECK(w.pulses == 3);
  });

  test("关门遇阻，开门机反弹到全开：能识别", [] {
    World w; w.run(2000); w.a(); w.run(20000); w.obstacle = 0.5; w.b(); w.run(24000);
    CHECK(w.pos == 1); CHECK(w.door.event() == Event::REVERSED);
  });

  test("停电重启后停在半路：A 和 B 都拒绝，D 可以恢复", [] {
    World w; w.pos = 0.5; w.run(2000);
    w.a(); w.run(2000); w.b(); w.run(2000); CHECK(w.pulses == 0);
    w.d(); w.run(20000); CHECK(w.pulses == 1); CHECK(w.pos == 1 || w.pos == 0);
  });

  test("全关门磁断线：不会把门当成关好", [] {
    World w; w.closed_wire_ok = false; w.run(2000);
    CHECK(!w.door.at_closed()); w.a(); w.run(2000); CHECK(w.pulses == 0);
  });

  test("刚启动就按 C：电机停下之前锁不会弹出", [] {
    for (int t = 500; t < 3000; t += 60) {
      World w; w.run(2000); w.a(); w.run(t); w.c(); w.run(4000);
      CHECK(w.strain_ms == 0); CHECK(!w.door.lock_output()); CHECK(w.motion == 0);
      w.a(); w.run(8000);  // 可能只是往回走一点，再按一次必须能开
      if (w.pos < 0.1) { w.a(); w.run(20000); }
      if (w.door.phase() == Phase::IDLE && w.door.event() == Event::REFUSED_DIRECTION) continue;
      CHECK(w.strain_ms == 0); CHECK(w.pos > 0.1);
    }
  });

  test("远程关门被拒绝：门不动，原因看得到", [] {
    World w; w.run(2000); w.a(); w.run(20000); const int n = w.pulses;
    w.door.refuse_remote_close(); w.run(3000);
    CHECK(w.pulses == n); CHECK(std::string(w.door.event_code()) == "remote_close_disabled");
    CHECK(std::string(w.door.status_code()) == "open");
    w.b(); w.run(20000); CHECK(std::string(w.door.event_code()) == "none");
  });

  test("没有指令门却动了：报警", [] {
    World w; w.run(2000); w.pos = 0.1; w.run(500);
    CHECK(w.door.event() == Event::UNEXPECTED_MOVE);
  });

  test("第一阶段不装锁（use_locks = false）", [] {
    World w; w.door.cfg.use_locks = false; w.locks_fitted = false; w.run(2000);
    w.a(); w.run(20000); CHECK(w.pos == 1); CHECK(w.lock_longest == 0);
    w.b(); w.run(20000); CHECK(w.pos == 0);
  });

  test("毫秒计数器约 49 天溢出时照常工作", [] {
    World w; w.now = 0xFFFFFFFFu - 4000; w.run(2000);
    w.a(); w.run(20000); CHECK(w.pos == 1); CHECK(w.strain_ms == 0);
    w.b(); w.run(20000); CHECK(w.pos == 0);
  });

  test("随机乱按 3000 轮：A 只会往开走，B 只会往关走", [] {
    unsigned seed = 12345;
    auto rnd = [&] { seed = seed * 1103515245u + 12345u; return (seed >> 16) & 0x7fff; };
    for (int round = 0; round < 3000; round++) {
      World w; w.motor_delay = 200 + rnd() % 1500; w.run(2000);
      for (int i = 0; i < 15; i++) {
        const int before = w.motion, k = rnd() % 3;
        const int pulses = w.pulses;
        if (k == 0) w.a(); else if (k == 1) w.b(); else w.c();
        w.run(1500);
        // 门磁范围内（两端各约 2 厘米）往回走一点无害，不算
        const bool in_travel = w.pos > 0.06 && w.pos < 0.94;
        if (in_travel && before == 0 && w.motion != 0 && w.pulses == pulses + 1) {
          CHECK(k != 2);
          CHECK(k != 0 || w.motion == 1);
          CHECK(k != 1 || w.motion == -1);
        }
        w.run(rnd() % 9000);
      }
      CHECK(w.strain_ms == 0); CHECK(w.lock_longest <= 8000);
    }
  });

  printf(failures ? "\n%d 处失败\n" : "\n全部通过\n", failures);
  return failures ? 1 : 0;
}
