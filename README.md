# Cyber Aquarium · 赛博鱼缸

在 ESP-Mosaico 开发板上运行的三个"棱镜全息"场景。屏幕上放一块分光棱镜，黑色部分是透明的，画面会像悬浮在棱镜里一样。

Three "prism hologram" scenes for the ESP-Mosaico board. Put a beam-splitter prism on the screen: black is transparent, so the picture appears to float inside the glass.

| 赛博鱼缸 Aquarium | 全息蝴蝶 Butterfly | 像素烟花 Fireworks |
|:---:|:---:|:---:|
| <img src="docs/aquarium.png" width="240" alt="Aquarium"> | <img src="docs/butterfly.png" width="240" alt="Butterfly"> | <img src="docs/fireworks.png" width="240" alt="Fireworks"> |
| 天窗式鱼缸，鱼群、焦散光、光束，可以投喂；长按切换正面 / 背面视角 | 三种皮肤：玻璃、X 光 HUD、全息故障风；长按散成粒子再聚回 | 40×40 LED 点阵烟花，四种爆炸形态 |

<sub>截图来自开发板屏幕（未放棱镜）。Screenshots captured from the board's display, without the prism.</sub>

## 操作 Controls

| 操作 | 作用 |
|---|---|
| 从屏幕左 / 右边缘横滑 | 切换场景 |
| 手指拖动 | 鱼群跟随 / 蝴蝶转向 / 在手指处放烟花 |
| 长按 | 鱼缸换视角；蝴蝶散成粒子 |
| **双击棱镜** | 投喂 / 换蝴蝶皮肤 / 放一发烟花（由板载加速度计识别敲击，不用碰按键，棱镜不会移位） |
| 单击 AI 键 | 同"双击棱镜" |
| 双击 AI 键 | 画面上下镜像（棱镜反向放置时使用，透过棱镜看画面和文字都是正的），设置会保存 |

双击棱镜的识别参数是按实测数据定的：静止噪声约 0.002 g，轻敲 0.05–0.10 g，正常力度 0.15–0.32 g，两下间隔 160–220 ms。阈值和时间窗在 `components/app_game_runtime/tap_probe.c` 开头；把 `private/tap_probe.h` 里的 `TAP_PROBE_OVERLAY` 改为 1 可以显示实时测量面板。

## 构建与安装 Build

本项目是 [esp-mosaico-vibe](https://github.com/esp-mosaico/esp-mosaico-vibe) 工作区里的一个应用，需要放在工作区的 `projects/` 目录下，并按工作区说明准备好固定版本的 ESP-IDF 和子模块。

This is an application for the esp-mosaico-vibe workspace. Clone it into the workspace's `projects/` directory and set up the pinned ESP-IDF and submodules as the workspace documents.

```sh
cd esp-mosaico-vibe/projects
git clone <this repository> pixel_fireworks
cd ..
python mosaico.py game sim --project projects/pixel_fireworks              # 电脑上的模拟器 Host simulator
python mosaico.py game build --project projects/pixel_fireworks            # 编译固件 Firmware build
python mosaico.py iris system-update --project projects/pixel_fireworks    # 安装到开发板 Install on the board
```

空白或未验证过的板子首次安装前，先按工作区文档执行 `python mosaico.py recover`。

## 目录 Layout

- `components/app_game_runtime/`：场景管理、输入、渲染
  - `aquarium.c`：赛博鱼缸
  - `butterfly.c`：全息蝴蝶
  - `tap_probe.c`：双击棱镜识别
  - `app_game_runtime.c`：场景切换、触摸 / 按键 / 加速度计输入、淡入淡出、翻转
- `components/app_game/`：烟花的纯 C 模型（不依赖图形）
- `main/game_entry.c`：引擎入口
- `game.sim.json`：模拟器使用的源文件列表

## License

Apache License 2.0，见 [LICENSE](LICENSE)。
