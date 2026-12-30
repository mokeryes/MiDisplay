# MiDisplay 游戏鼠标采集与离线分析

本专题以 `ceaefae` 为基准，研究 Mac 鼠标通过 Soft KVM 操作 Windows 游戏。只记录鼠标相对移动和按钮时序，不修改现有输入、合并、轮询或网络协议。不采集按键内容、屏幕或游戏进程。默认关闭。数据保存在各自机器，分析页面不联网。轨迹和点击时间仍然属于操作记录，分享前请确认范围。

## 准备同一版应用

两台机器使用同一专题提交。普通 dev 版本不识别录制命令。下面的命令在仓库根目录执行。

- Windows 用 PowerShell 运行 `.\windows\build.ps1`，生成 `windows\build\Release`。编译不替换当前运行的应用。测试前确认实际启动的是专题版本。
- Mac 运行 `./test.sh`、`./build.sh`，确认 `codesign --verify --deep --strict build/MiDisplay.app` 成功，`codesign -dr - build/MiDisplay.app` 为稳定签名且不含 `cdhash`。本地覆盖安装使用项目原有 `./install.sh`。
- Windows 可通过 `.\tools\game_mouse\baseline\build.ps1` 生成独立直连采集器。详见 [直连说明](baseline/README.md)。
- 浏览器直接打开 [viewer.html](viewer.html)。无需服务器或第三方库。命令行报告、合成样本和分析测试使用 Node.js 20 或更新版本。

如通过本地增量 Git bundle 向 Mac 交付专题，先将 bundle 拷到 Mac 桌面，在包含基准提交的仓库执行以下命令。它会创建新的独立工作目录，已有同名分支时 Git 会停止，避免覆盖其他开发工作。

~~~sh
git fetch origin dev
git fetch ~/Desktop/MiDisplay-GameMouse.bundle refs/heads/perf/kvm-game-mouse
git worktree add -b perf/kvm-game-mouse ../MiDisplay-GameMouse FETCH_HEAD
cd ../MiDisplay-GameMouse
git rev-parse --short HEAD
./test.sh
./build.sh
~~~

## 跨屏采集

两端均运行专题版并建立 Soft KVM 连接。在两台机器上依次执行对应的 start 命令。每端各有自己的到期时间，文件名不同也能按事件序号配对。默认 1800 秒，可指定 1–3600 秒。建议先录 30 秒确认可用，再开始整局测试。

**Mac 终端**

~~~sh
bash tools/game_mouse/record.sh start 1800
bash tools/game_mouse/record.sh status
~~~

**Windows PowerShell**

~~~powershell
.\tools\game_mouse\record.ps1 start 1800
.\tools\game_mouse\record.ps1 status
~~~

等待约 2 秒再查 status。控制文件只表示已请求录制，看到目标文件大小随跨屏操作增长才表示采集生效。先把鼠标移至 Windows 屏幕，连续画圈、左右折返并点击各数次。若无文件或仅有起始标记，请确认运行版本、输入方向和共享状态。尝试前记录 DPI、鼠标回报率、指针速度、游戏灵敏度、刷新率、帧率上限、网络介质以及 Mac 控制中心是否打开。

提前结束时分别执行 `bash tools/game_mouse/record.sh stop` 和 `.\tools\game_mouse\record.ps1 stop`。两端都等待至少两秒再复制文件。到期自动停止。关掉程序后重新打开，原请求未过期时可能续写同一文件。每轮测试建议单独开始和停止。

| 端 | 采集文件 |
|---|---|
| Mac | `~/Library/Logs/MiDisplay/GameMouse/mac-*.mgt` |
| Windows | `%LOCALAPPDATA%\MiDisplay\Logs\GameMouse\win-*.mgt` |
| Windows 直连 | `%LOCALAPPDATA%\MiDisplay\Logs\GameMouse\direct-*.mgt` |

1000 Hz 连续操作、每个移动每端最多记录四个常规阶段，30 分钟约为每端 461 MB，加上点击、标记和独立对照。请预留空间。磁盘写入失败可能造成尾记录缺失。出现溢出、失败或开始结束标记异常的样本不宜直接用作性能结论。

## 对照实验

1. 鼠标直连 Windows，完全退出 MiDisplay，运行 `.\tools\game_mouse\baseline\build\MouseBaseline.exe --seconds 1800`。
2. 保持直连，启动 MiDisplay，再用同一工具录一轮。直连工具每次都需手动启动，按 Ctrl+C 可提前结束。
3. 同一鼠标连接 Mac，用两台机器的 start 命令采集双端有线跨屏记录。无线独立成组。
4. 以后每轮只改变一个设置或一个开发提交。每个场景重复相同操作，至少包含慢速微调、快速反向、急停、移动后点击和贴边。请记下感觉异常时相对开局的秒数，避免同时移动第二只鼠标。

对照工具只记录 WM_INPUT 的到达与相对位移，不能把直连消息间隔当成直连输入到显示器的时延。请先比较同一阶段的分布。不要仅凭不同轮次的位移总和或移动间隔判断手感。

## 打开报告

在同一个文件选择框中同时选中同一轮的 Mac 和 Windows 文件。也可以选择一个单端文件，或单独打开直连记录。再点“加入对照”选择第二轮。切换指标查看移动速率、事件频率、延迟峰值、间隔与轨迹，支持缩放、手动输入秒数和定位峰值。细查面板展示焦点前后各 10 毫秒的事件，每端上限 256 条，支持局部 CSV 导出。

可附加一份 UTF-8 CSV，第一行严格为 `elapsed_ms,frame_ms`。每行分别填写相对报告时间零点的毫秒数、该帧耗时毫秒数，按时间递增。零点为双端已对齐的首个鼠标阶段，单端取其首条鼠标记录。外部帧数据需要事先按同一零点校准。本工具不自动捕获游戏呈现或 GPU 时间。

**可选命令行报告**

~~~sh
node tools/game_mouse/report.js -o build/game-report mac-123.mgt win-456.mgt --compare direct-789.mgt
~~~

指定一个新输出目录。再次使用相同目录会重写其中的报告文件。生成离线单文件 `report.html`、含分箱摘要的 `summary.json` 和微秒单位的 `metrics.csv`。单文件报告不内嵌原始事件，需重新打开 .mgt 文件才能逐事件检查。摘要仍包含相对轨迹和输入文件名。

**本地自测和演示**

~~~sh
node --test tools/game_mouse/tests/analysis.test.js
node tools/game_mouse/tests/fixture.js build/game-sample
node tools/game_mouse/report.js -o build/game-demo build/game-sample/mac-synthetic.mgt build/game-sample/win-synthetic.mgt
~~~

生成器不会访问输入设备。合成记录用于验证计算和报告布局。测量口径、限制与二进制协议详见 [FORMAT.md](FORMAT.md)。
