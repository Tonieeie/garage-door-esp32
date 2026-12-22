// 车库门控制逻辑（纯 C++，不依赖 ESPHome，方便在电脑上模拟测试）
//
// 前提：开门机只有一个"墙壁按钮"接口，按一下动一步：
//   停着 -> 动；动着 -> 停；停在半路再按 -> 往反方向动。
// 这是同类开门机的通常做法，到货后必须实测确认（见 README 第 4 节）。
#pragma once
#include <cstdint>

namespace garage {

struct Config {
  bool use_locks = true;                // 第一阶段还没装电磁锁时设 false
  uint32_t pulse_ms = 400;              // "按"墙壁按钮的时长
  uint32_t pulse_gap_ms = 800;          // 两次"按"之间至少隔多久
  uint32_t pre_unlock_ms = 500;         // 锁舌先缩回，再启动电机
  uint32_t leave_timeout_ms = 5000;     // 启动后这么久门还没离开原位 = 故障
  uint32_t hold_after_leave_ms = 1000;  // 门离开后锁再多通电一会儿
  uint32_t partial_unlock_ms = 3000;    // 从半开位置启动时锁通电多久
  uint32_t travel_timeout_ms = 25000;   // 全程最长时间，到货后按实测 + 3 秒改
  uint32_t settle_ms = 1500;            // 到位后等开门机自己停稳
  uint32_t lock_max_ms = 8000;          // LY-03 标称通电不能超过 10 秒
  uint32_t lock_ready_ms = 1000;        // 锁的"热量"降到这以下才允许再开锁
};

enum class Phase : uint8_t { IDLE, UNLOCKING, OPENING, CLOSING, MOVING };
enum class Dir : uint8_t { UNKNOWN, OPEN, CLOSE };
enum class Event : uint8_t {
  NONE,
  REFUSED_DIRECTION,   // 再按一下会往反方向走，所以不执行
  REFUSED_BUSY,        // 刚到位或上一次动作还没做完
  REFUSED_LOCK_HOT,    // 锁刚通过电，要歇一下
  REFUSED_SENSOR,      // 两个门磁同时触发，接线或位置有问题
  DID_NOT_MOVE,        // 发了指令但门没离开原位
  TRAVEL_TIMEOUT,      // 动了，但没按时到位
  REVERSED,            // 走到一半又回到原位（多半是遇阻反弹）
  UNEXPECTED_MOVE,     // 没有指令，门却离开了关闭位置
  REMOTE_CLOSE_OFF,    // 网络指令要关门，但配置里没允许
};

class Door {
 public:
  Config cfg;

  // ---- 指令 ----
  void open(uint32_t now) {
    if (phase_ == Phase::OPENING || phase_ == Phase::UNLOCKING) return;
    if (moving()) { stop(now); return; }  // 正在关：先停，再按一次才开
    if (!ready(now)) return;
    if (at_open_) return;
    if (next_dir() != Dir::OPEN) { event_ = Event::REFUSED_DIRECTION; return; }
    start(Dir::OPEN, now);
  }

  void close(uint32_t now) {
    if (phase_ == Phase::CLOSING) return;
    if (moving() || phase_ == Phase::UNLOCKING) { stop(now); return; }
    if (!ready(now)) return;
    if (at_closed_) return;
    if (next_dir() != Dir::CLOSE) { event_ = Event::REFUSED_DIRECTION; return; }
    start(Dir::CLOSE, now);
  }

  // 门没在动的时候绝不发脉冲，否则"停止"会变成"启动"
  void stop(uint32_t = 0) {
    if (phase_ == Phase::UNLOCKING) {  // 电机还没启动，取消即可
      phase_ = Phase::IDLE;
      lock_ = false;
      return;
    }
    if (!moving()) return;
    // 上次在门磁范围内被停下、这次又刚启动：开门机往哪走甚至动没动都说不准，
    // 现在补一个脉冲可能反而启动它。等门离开门磁（约两厘米）立刻停
    if (uncertain_start_ && !left_) { stop_wanted_ = true; return; }
    stopped_in_place_ = !left_;
    if (phase_ == Phase::OPENING) after_stop_ = Dir::CLOSE;
    else if (phase_ == Phase::CLOSING) after_stop_ = Dir::OPEN;
    else after_stop_ = Dir::UNKNOWN;
    phase_ = Phase::IDLE;
    event_ = Event::NONE;
    pulse_pending_ = true;
    stopping_ = true;
  }

  // D 键：等于按一下墙壁按钮。方向不确定时用它，人必须在旁边看着
  void step(uint32_t now) {
    if (moving() || phase_ == Phase::UNLOCKING) { stop(now); return; }
    if (!ready(now)) return;
    start(next_dir(), now);
  }

  void refuse_remote_close() { event_ = Event::REMOTE_CLOSE_OFF; }

  // ---- 每 20 毫秒左右调用一次 ----
  void tick(uint32_t now, bool closed_sensor, bool open_sensor) {
    if (!begun_) {
      begun_ = true;
      last_tick_ = now;
      at_closed_ = closed_sensor;
      at_open_ = open_sensor;
      arrived_at_ = now - cfg.settle_ms;
      last_pulse_end_ = now - cfg.pulse_gap_ms;
    }
    const uint32_t dt = now - last_tick_;
    last_tick_ = now;
    const bool was_closed = at_closed_;
    const bool was_open = at_open_;
    at_closed_ = closed_sensor;
    at_open_ = open_sensor;

    switch (phase_) {
      case Phase::IDLE:
        // 停止脉冲还没发出去，门自己先到位了：取消，否则会把它又启动
        if (stopping_ && pulse_pending_ &&
            ((!was_closed && at_closed_) || (!was_open && at_open_))) {
          pulse_pending_ = false;
          after_stop_ = Dir::UNKNOWN;
          arrived_at_ = now;
        }
        if (was_closed && !at_closed_) {
          after_stop_ = Dir::UNKNOWN;
          event_ = Event::UNEXPECTED_MOVE;
        }
        break;

      case Phase::UNLOCKING:
        if (now - phase_since_ >= cfg.pre_unlock_ms) begin_motion(now);
        break;

      case Phase::OPENING:
      case Phase::CLOSING:
      case Phase::MOVING:
        update_motion(now);
        break;
    }

    update_lock(now, dt);
    update_pulse(now);
  }

  // ---- 输出 ----
  bool lock_output() const { return lock_; }
  bool opener_output() const { return pulse_; }

  // ---- 状态 ----
  Phase phase() const { return phase_; }
  Event event() const { return event_; }
  bool at_closed() const { return at_closed_; }
  bool at_open() const { return at_open_; }
  bool moving() const {
    return phase_ == Phase::OPENING || phase_ == Phase::CLOSING || phase_ == Phase::MOVING;
  }
  // 再按一下墙壁按钮，门会往哪边走
  Dir next_dir() const {
    if (at_closed_ && at_open_) return Dir::UNKNOWN;
    // 门刚动一点就被停下时门磁还显示"在位"，此时猜错也只会往回走一两厘米到底
    if (at_closed_) return Dir::OPEN;
    if (at_open_) return Dir::CLOSE;
    return after_stop_;
  }

  // 给程序读的固定代码，dashboard 判断用这两个，不要去匹配中文
  const char *status_code() const {
    switch (phase_) {
      case Phase::UNLOCKING: return "unlocking";
      case Phase::OPENING: return "opening";
      case Phase::CLOSING: return "closing";
      case Phase::MOVING: return "moving";
      default: break;
    }
    if (at_closed_ && at_open_) return "sensor_error";
    if (at_closed_) return "closed";
    if (at_open_) return "open";
    return "stopped";
  }

  const char *event_code() const {
    switch (event_) {
      case Event::REFUSED_DIRECTION: return "refused_direction";
      case Event::REFUSED_BUSY: return "refused_busy";
      case Event::REFUSED_LOCK_HOT: return "refused_lock_hot";
      case Event::REFUSED_SENSOR: return "refused_sensor";
      case Event::DID_NOT_MOVE: return "did_not_move";
      case Event::TRAVEL_TIMEOUT: return "travel_timeout";
      case Event::REVERSED: return "reversed";
      case Event::UNEXPECTED_MOVE: return "unexpected_move";
      case Event::REMOTE_CLOSE_OFF: return "remote_close_disabled";
      default: return "none";
    }
  }

  const char *status_text() const {
    switch (phase_) {
      case Phase::UNLOCKING: return "正在开锁";
      case Phase::OPENING: return "正在开门";
      case Phase::CLOSING: return "正在关门";
      case Phase::MOVING: return "正在移动";
      default: break;
    }
    if (at_closed_ && at_open_) return "门磁异常";
    if (at_closed_) return "已关好";
    if (at_open_) return "已全开";
    return "停在半路";
  }

  const char *event_text() const {
    switch (event_) {
      case Event::REFUSED_DIRECTION: return "方向不对或不确定，没有执行。按另一个方向，或在门旁边按 D";
      case Event::REFUSED_BUSY: return "刚到位，等一两秒再按";
      case Event::REFUSED_LOCK_HOT: return "电磁锁在降温，等几秒再按";
      case Event::REFUSED_SENSOR: return "两个门磁同时触发，检查门磁";
      case Event::DID_NOT_MOVE: return "门没有动，检查锁舌和开门机";
      case Event::TRAVEL_TIMEOUT: return "没有按时到位，去现场看一下";
      case Event::REVERSED: return "门中途退回，可能碰到了东西";
      case Event::UNEXPECTED_MOVE: return "没有指令，门却离开了关闭位置";
      case Event::REMOTE_CLOSE_OFF: return "没有开放远程关门，请在现场用遥控器关";
      default: return "正常";
    }
  }

 private:
  bool ready(uint32_t now) {
    event_ = Event::NONE;
    if (at_closed_ && at_open_) { event_ = Event::REFUSED_SENSOR; return false; }
    if (pulse_ || pulse_pending_ || now - last_pulse_end_ < cfg.pulse_gap_ms ||
        now - arrived_at_ < cfg.settle_ms) {
      event_ = Event::REFUSED_BUSY;
      return false;
    }
    return true;
  }

  void start(Dir dir, uint32_t now) {
    dir_ = dir;
    // 只有确定是关门时才不开锁
    if (cfg.use_locks && dir != Dir::CLOSE) {
      if (lock_heat_ > cfg.lock_ready_ms) { event_ = Event::REFUSED_LOCK_HOT; return; }
      lock_ = true;
      phase_ = Phase::UNLOCKING;
      phase_since_ = now;
      return;
    }
    begin_motion(now);
  }

  void begin_motion(uint32_t now) {
    phase_ = dir_ == Dir::OPEN ? Phase::OPENING : dir_ == Dir::CLOSE ? Phase::CLOSING : Phase::MOVING;
    phase_since_ = now;
    started_closed_ = at_closed_;
    left_ = !at_closed_ && !at_open_;
    left_since_ = now;
    uncertain_start_ = stopped_in_place_;
    stopped_in_place_ = false;
    stop_wanted_ = false;
    after_stop_ = Dir::UNKNOWN;
    pulse_pending_ = true;
    stopping_ = false;
  }

  void finish(Event e, uint32_t now) {
    phase_ = Phase::IDLE;
    event_ = e;
    arrived_at_ = now;
    lock_ = false;
    if (e == Event::DID_NOT_MOVE || e == Event::TRAVEL_TIMEOUT) after_stop_ = Dir::UNKNOWN;
  }

  void update_motion(uint32_t now) {
    if (!left_) {
      const bool still_there = started_closed_ ? at_closed_ : at_open_;
      if (!still_there) {
        left_ = true;
        left_since_ = now;
        if (stop_wanted_) stop();
      } else if (now - phase_since_ >= cfg.leave_timeout_ms) {
        // 不再补发脉冲：此刻再"按"一下可能是停，也可能是反向，说不准。
        // 本来就在目标位置附近、只是补走最后一点的，算正常到位
        const bool already_there = (phase_ == Phase::CLOSING && at_closed_) || (phase_ == Phase::OPENING && at_open_);
        finish(already_there ? Event::NONE : Event::DID_NOT_MOVE, now);
      }
      return;
    }
    if (at_closed_ || at_open_) {
      const bool expected = phase_ == Phase::MOVING || (phase_ == Phase::OPENING ? at_open_ : at_closed_);
      finish(expected ? Event::NONE : Event::REVERSED, now);
      return;
    }
    if (now - phase_since_ >= cfg.travel_timeout_ms) finish(Event::TRAVEL_TIMEOUT, now);
  }

  void update_lock(uint32_t now, uint32_t dt) {
    if (lock_ && moving()) {
      if (started_closed_) {
        if (left_ && now - left_since_ >= cfg.hold_after_leave_ms) lock_ = false;
      } else if (now - phase_since_ >= cfg.partial_unlock_ms) {
        lock_ = false;
      }
    }
    // 按停以后，等停止脉冲发完、电机真的停了再让锁舌弹出
    if (lock_ && phase_ == Phase::IDLE && !pulse_pending_ && !pulse_) lock_ = false;
    // 通电时升温，断电后按三分之一的速度降温；到上限一律断电
    if (lock_) {
      lock_heat_ += dt;
      if (lock_heat_ >= cfg.lock_max_ms) lock_ = false;
    } else {
      const uint32_t cool = dt / 3 + 1;
      lock_heat_ = lock_heat_ > cool ? lock_heat_ - cool : 0;
    }
  }

  void update_pulse(uint32_t now) {
    if (pulse_) {
      if (now - pulse_since_ >= cfg.pulse_ms) {
        pulse_ = false;
        last_pulse_end_ = now;
      }
    } else if (pulse_pending_ && now - last_pulse_end_ >= cfg.pulse_gap_ms) {
      pulse_pending_ = false;
      pulse_ = true;
      pulse_since_ = now;
    }
  }

  Phase phase_ = Phase::IDLE;
  Event event_ = Event::NONE;
  Dir dir_ = Dir::UNKNOWN;
  Dir after_stop_ = Dir::UNKNOWN;
  bool begun_ = false, at_closed_ = false, at_open_ = false;
  bool started_closed_ = false, left_ = false, stopping_ = false;
  bool stopped_in_place_ = false, uncertain_start_ = false, stop_wanted_ = false;
  bool lock_ = false, pulse_ = false, pulse_pending_ = false;
  uint32_t last_tick_ = 0, phase_since_ = 0, left_since_ = 0, arrived_at_ = 0;
  uint32_t pulse_since_ = 0, last_pulse_end_ = 0, lock_heat_ = 0;
};

// 整个程序只用这一个实例，YAML 里写 garage::door。
// 不能放进 YAML 的 globals：ESPHome 会把 globals 的声明排在这个头文件前面，编译不过
inline Door door;

}  // namespace garage
