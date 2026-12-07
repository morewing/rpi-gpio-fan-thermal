# rpi-gpio-fan-thermal

树莓派上用一个三极管驱动普通两线风扇，按 CPU 温度自动开停。纯 C，不依赖 wiringPi / libgpiod / lgpio，直接 mmap `/dev/gpiomem` 操作 BCM GPIO 寄存器。

我最初的动机很简单：手头只有一个两线风扇和一个三极管，而树莓派 4B 空载就有 60℃ 左右，想要「热了才吹、凉了就停」，又不想为这点事装一堆库。于是有了这 200 行代码。

## 特性

- **零依赖**：只用 libc，`gcc` 一条命令编译完就能跑
- **两种控制模式**：`pwm`（软件 PWM 调速，25Hz）与 `auto`（开关量温控，默认 80℃ 开 / 70℃ 关）
- **带迟滞**：`auto` 模式用「开/关双阈值」做回差，避免在阈值附近反复启停
- **瞬时触发 + 平滑关断**：开判断用当前温度（到点立刻吹），关判断用 EMA 平滑值（不会被噪声拉回）
- **静默常驻**：作为 systemd 服务运行时无任何标准输出，只有异常进 journal
- **最小权限**：service 以普通用户 + `gpio` 组运行，不以 root 身份跑

## 硬件接线

默认配置对应 GPIO18（物理引脚 12）。下面是最常见的低边开关接法（NPN 三极管或 N-MOSFET）：

```
                 +5V
                  │
              ┌───┴───┐
              │ 风扇  │   两线风扇
              └───┬───┘
                  │
                ┌─┴─┐   集电极 / 漏极
    GPIO18 ──[1kΩ]──┤   │
                └─┬─┘   发射极 / 源极
                  │
                 GND
```

要点：

- 三极管基极串 1kΩ 左右电阻，别直连 GPIO
- 风扇和树莓派必须**共地**
- 风扇电流超过 500mA 请换逻辑电平 MOSFET（如 AO3400、IRLML2502），普通 2N3904/8550 撑不住
- 风扇是感性负载，建议在风扇两端反接一个续流二极管（如 1N4148）

### 你的接法可能是反的

本机实测是**低电平导通**（低边驱动反相接了基极，或用了 PNP 高边），所以代码里 `ACTIVE_LOW = 1`。

如果你用上图的标准低边接法，把 `fanctl.c` 顶部改成：

```c
#define ACTIVE_LOW 0
```

判断方法：先 `fanctl on`，风扇转 = 高电平导通（改 0）；`fanctl off` 反而转 = 低电平导通（保持 1）。

## 编译

```bash
gcc -O2 -Wall -Wextra -o fanctl fanctl.c
```

交叉编译或换架构也无需改代码，BCM2711 的寄存器偏移在 32/64 位下一致。

## 权限

读取 `/dev/gpiomem` 需要 `gpio` 组：

```bash
sudo usermod -aG gpio $USER
# 重新登录后生效，验证：
groups | grep gpio && ./fanctl status
```

## 用法

```bash
./fanctl on                 # 全速开
./fanctl off                # 停转
./fanctl status             # 查看引脚电平、风扇状态、当前温度
./fanctl temp               # 只打印温度，如 61.3
./fanctl pwm 40             # 40% 占空比（前台常驻，Ctrl+C 结束）
./fanctl auto               # 温控常驻，默认 80℃ 开 / 70℃ 关
./fanctl auto 75 65         # 自定义阈值：75℃ 开 / 65℃ 关
```

### 示例：跑一段温控看曲线

```bash
FANCTL_DEBUG=1 ./fanctl auto 55 50
# temp=57.9 ema=57.9 fan=ON
# temp=56.2 ema=57.4 fan=ON
# temp=49.8 ema=51.2 fan=ON
# temp=47.1 ema=48.9 fan=OFF
```

`FANCTL_DEBUG` 只往 stderr 打，不设就是完全静默的。

### 示例：压测触发 80℃

```bash
# 四核满载两分钟（注意 nohup，SSH 断开否则被 SIGHUP 杀掉）
for i in 1 2 3 4; do nohup timeout 120 yes > /dev/null 2>&1 & done
watch -n1 'fanctl status'
```

在本机实测：满载约 2 分钟到 80℃，触发全速后 30 秒内降 6℃。

## 安装为系统服务

```bash
sudo bash install-fanctl-system.sh
```

脚本会编译并安装到 `/usr/local/bin/fanctl`、写入 `/etc/systemd/system/fanctl.service`、`enable --now`，并自动把 unit 里的 `User=` 换成调用 `sudo` 的那个用户。

之后：

```bash
systemctl status fanctl
sudo systemctl restart fanctl
sudo journalctl -u fanctl -f
```

> **注意**：`fanctl.service` 里写的是 `User=doubao`，不过安装脚本会自动替换成你调用 `sudo` 的那个用户，一般不用管。保留 `SupplementaryGroups=gpio` 才有 GPIO 权限。

也可以手工装：

```bash
sudo install -m 755 fanctl /usr/local/bin/fanctl
sudo install -m 644 fanctl.service /etc/systemd/system/fanctl.service
sudo systemctl daemon-reload && sudo systemctl enable --now fanctl
```

## 温控参数

改 `fanctl.c` 顶部的宏，或直接用命令行参数覆盖：

| 宏 | 默认 | 含义 |
|---|---|---|
| `T_ON_DEF` | 80.0 | 高于此温度全速开 |
| `T_OFF_DEF` | 70.0 | 低于此温度关 |
| `SAMPLE_MS` | 1000 | 采样周期（毫秒） |
| `PWM_HZ` | 25 | 软件 PWM 频率，仅 `pwm` 模式用 |
| `ACTIVE_LOW` | 1 | 1 = 低电平导通 |
| `PIN` | 18 | GPIO 编号（BCM 编号） |

调参建议：

- 回差（`T_ON_DEF - T_OFF_DEF`）留 5~10℃，太小会反复启停
- 本机散热偏弱，80/70 是比较稳的组合；若外壳通风好可以降到 70/60
- 两线风扇低速会堵转，所以 `pwm` 模式不建议低于 25%

## 实现说明

- `GPFSEL` 切换输入再切输出，避免切换瞬间引脚毛刺让风扇抽一下
- 电平从 `GPLEV` 读，即使引脚处于输出模式也能读到真实电平，比解析 `pinctrl get` 的文本稳
- `pwm` 是软件 PWM：`clock_nanosleep` / `nanosleep` 阻塞等待，不忙等，守护进程 CPU 占用 0.0%
- 想用硬件 PWM 需要 `dtoverlay=pwm-2chan` 并操作 `/sys/class/pwm`，本方案不依赖它
- 温度源：`/sys/class/thermal/thermal_zone0/temp`（毫摄氏度）

## 已知限制

- 只支持 Pi 4 及以前的 32 位 GPIO 寄存器布局（BCM2711）；Pi 5 的 RP1 走的是另一套，未适配
- 软件 PWM 在 25Hz 对风扇够用，但驱动 LED、舵机会抖动
- 用一个 flock 锁住 `auto` 单实例，不防多用户同时跑不同模式

## License

MIT
