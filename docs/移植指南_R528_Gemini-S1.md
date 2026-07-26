# openvela R528(Gemini-S1)平台移植指南

本文档说明将 openvela 适配到 Allwinner R528 / Gemini-S1 开发板的方法,涵盖 BSP
结构、内核配置、openvela 独有框架适配、以及新增外设驱动。对应赛题第一阶段
"平台适配"的移植说明要求。

## 1. 平台概况

| 项目 | 规格 |
|---|---|
| 主控芯片 | Allwinner R528(sun8iw20),ARM Cortex-A7 双核,1.2GHz |
| 内存 | 128MB DDR3 |
| 存储 | 256MB SPI NAND(Winbond W25N02KV) |
| 无线 | Realtek RTL8733BS(SDIO WiFi + 蓝牙) |
| 显示 | SPI LCD(ILI9341)+ 电容/电阻触摸 |
| 传感器 | SHTC3(温湿度)、LTR553(光照/接近)、SGP30(空气质量) |
| 其他外设 | 红外收发(IR-RX/PB7, IR-TX/PB0)、RGB LED、按键(LRADC) |

### 移植路径说明

本作品选择**路径 B(已有平台深度适配)**。R528 的芯片级 arch 与基础 BSP 由
openvela vendor 层(`vendor/allwinnertech`)提供,本队在其上完成 openvela 独有
框架适配,并新增了 NuttX 上游不存在的外设驱动(SGP30 空气质量传感器、红外场景
收发链路等),满足路径 B "必须完成框架适配且新增上游不存在驱动"的要求。

## 2. BSP 目录结构

```
vendor/allwinnertech/
├── boards/r528/r528s3-gemini-s1/     # 板级 BSP
│   ├── Kconfig                       # 板级配置项
│   ├── configs/
│   │   ├── nsh_minidisplay/defconfig # 主用配置(带 LVGL 显示)
│   │   ├── nsh/defconfig             # 纯 NSH 配置
│   │   └── bootloader/defconfig
│   ├── include/
│   │   ├── board.h                   # 板级定义(LED/引脚)
│   │   └── board_memorymap.h         # 内存布局
│   ├── scripts/
│   │   ├── Make.defs                 # 工具链/链接接线(ARCHSCRIPT)
│   │   └── sdram.ld.S                # 链接脚本(SDRAM 布局)
│   └── src/                          # 板级初始化源码
│       ├── r528_boot.c               # 早期启动
│       ├── r528_bringup.c            # 外设 bring-up
│       ├── r528_appinit.c            # 应用初始化入口
│       └── r528_leds.c               # 板载 LED
└── chips/r528/                       # 芯片级 arch 与 HAL 驱动
    └── drivers/rtos-hal/hal/source/
        ├── sensor/sgp30/             # 【新增】SGP30 空气质量驱动
        ├── sensor/temperature/shtc3.c
        ├── sensor/als/ltr553.c
        ├── cir_tx/                   # 红外发射驱动
        └── cir_rx/                   # 红外接收驱动
```

## 3. 系统启动与基础适配

通过 `CONFIG_ARCH_CHIP_R528=y` 选中 R528 芯片支持,芯片与板级代码经
`CONFIG_ARCH_CHIP_CUSTOM_DIR`、`CONFIG_ARCH_BOARD_CUSTOM_DIR` 以树外目录形式
挂入构建:

```
CONFIG_ARCH_CHIP_CUSTOM_DIR="../vendor/allwinnertech/chips/r528"
CONFIG_ARCH_BOARD_CUSTOM_DIR="../vendor/allwinnertech/boards/r528/r528s3-gemini-s1"
```

启动链:`r528_boot.c`(早期硬件/SDRAM 初始化)→ `r528_bringup.c`(挂载 NAND、
注册字符设备与传感器)→ `r528_appinit.c`(应用初始化)→ NSH Shell 可交互。
串口控制台默认使用 UART2(PC0/PC1),GPIO/定时器随内核启动可用。

## 4. 网络连接(WiFi + TLS)

- WiFi:Realtek RTL8733BS,经 SDIO 接入。关键配置:
  ```
  CONFIG_IEEE80211_REALTEK_WIFI=y
  CONFIG_IEEE80211_REALTEK_WIFI_RTL8733BS=y
  CONFIG_MMCSD_SDIO=y
  CONFIG_NET=y            # TCP/IP 协议栈
  ```
- TLS:mbedTLS(`CONFIG_MBEDTLS_THREADING_PTHREAD=y`),供 AI Agent 以
  HTTPS/WSS 访问 LLM 与语音云服务。
- 联通验证:`vendor/allwinnertech/apps/wifi_test` 可测试 SDIO WiFi 连接;
  AI Agent 成功调用云端 LLM 即证明 TCP/IP + TLS + 外网访问链路完整。

## 5. openvela 独有框架适配(≥2 项,实际完成多项)

| 框架 | 配置项 | 适配情况 |
|---|---|---|
| **AI Agent** | `CONFIG_AI_AGENT`、`CONFIG_IR_SCENE_MANAGER=y` | 运行 Agent,新增空调/环境等自定义 Tool 与 Skill |
| **LVGL 图形** | `CONFIG_GRAPHICS_LVGL=y` | ILI9341 SPI 屏 + 触摸,环境仪表盘与空调管理 UI |
| **uORB 消息总线** | `CONFIG_UORB` / `CONFIG_SENSORS` | SHTC3/LTR553/SGP30 传感器数据经 uORB 发布订阅 |
| **蓝牙** | `CONFIG_BLUETOOTH=y`(Zblue 协议栈) | BLE + A2DP-Sink,蓝牙灯控示例 |

## 6. 新增外设驱动(NuttX 上游不存在)

| 驱动 | 路径 | 说明 |
|---|---|---|
| **SGP30 空气质量** | `chips/r528/.../sensor/sgp30/`(sgp30.c、sgp30_uorb.c) | CO2eq/TVOC 测量,I2C(TWI2),含 CRC 校验、基线管理、故障自恢复与 uORB 发布。NuttX 上游无此驱动 |
| **红外发射(CIR-TX)** | `chips/r528/.../cir_tx/`(hal_cir_tx.c) | PB0 载波调制发射,供空调红外场景重放 |
| **红外接收(CIR-RX)** | `chips/r528/.../cir_rx/`(hal_cir_rx.c) | PB7 红外解码,供空调遥控信号学习 |
| SHTC3 温湿度 / LTR553 光接近 | `sensor/temperature/shtc3.c`、`sensor/als/ltr553.c` | I2C 传感器,经 uORB 供 Agent 感知 |

配置项:`CONFIG_DRIVERS_CIR_TX=y`、`CONFIG_DRIVERS_CIR_RX=y`,传感器经
`CONFIG_SENSORS_*` 启用。

## 7. 编译与烧录

```bash
# 配置(以带显示的主用配置为例)
./build.sh r528s3-gemini-s1:nsh_minidisplay

# 产物烧录到 SPI NAND(经 USB Type-C,支持固件烧录与 ADB 调试)
# 具体烧录工具参见 Allwinner PhoenixSuit / 官方烧录流程
```

启动后串口(UART2,115200)可见内核启动日志与 NSH 提示符。

## 8. 稳定性说明

系统可长时间运行 NSH、LVGL UI、AI Agent 与多传感器采集不崩溃。传感器驱动内置
故障自恢复(如 SGP30 连续失败达阈值后自动 `SNIOC_RESET` 重初始化),提升长稳。

## 9. 参考资料

本移植工作参考的官方文档与规范：

| 资源 | 地址 / 位置 |
|---|---|
| NuttX 移植指南 | https://nuttx.apache.org/docs/latest/guides/porting.html |
| openvela 文档站 | https://doc.openvela.com |
| openvela 源码 | https://github.com/open-vela （Gitee / GitCode 同步镜像） |
| 现有 BSP 参考 | 源码仓 `nuttx/boards/` 目录 |
| openvela AI Agent 文档 | 源码仓 `packages/ai_agent/docs/` |
| Allwinner R528 开发资源 | https://www.aw-ol.com/ |

本 BSP 的目录结构、Kconfig / defconfig 组织方式与链接脚本写法均遵循 NuttX 上游
BSP 规范及 openvela vendor 层既有板级实现（`vendor/allwinnertech/boards/r528/`
下其他板型）的约定。

## 附:红外收发链路验证

红外收发已在实际硬件上完整打通:

- **接收(IR-RX / PB7)**:可学习空调遥控器原始红外信号,双次采集校验后存入场景。
- **发射(IR-TX / PB0)**:引脚复用回读一致(`requested=3 actual=3`),载波
  38kHz、占空比 33% 正确编程,FIFO 完整排空无欠载;**实测可成功发射红外并控制
  空调等家电响应**。

完整链路(UI/Agent → 场景服务 → LIRC → CIR-TX → 家电响应)可由日志逐层验证,
详见[端到端演示记录](端到端演示记录.md)。
