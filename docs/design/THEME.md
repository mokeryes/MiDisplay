# MiDisplay 双端主题系统架构

> 第十一阶段 · [G08、G11、G12 裁决](P0_REVIEW.md)。以下约定固定首版双主题的语义。原生包和加载器仍待实施。

### 首版主题与渲染边界

| 项目 | 决策 |
|---|---|
| 目录 | 内置基准 `liquid-glass`，第二主题 `hybrid-neumorphism`。网页短名 glass、hybrid 仅供模拟。下文 quiet-ink 仅为格式教学示例 |
| 无记录与恢复默认 | 新装、无记录升级和恢复默认使用 liquid-glass 与 system。外观模式与主题独立。恢复不改变其他偏好，尤其不覆盖减少动态效果、减少透明度、托盘显隐和路由视图 |
| 隔离预览 | 使用固定样例，不读设备，不共享实时音频与任务。预览中的明暗只影响预览。应用时选主题，保留用户当前外观模式 |
| 混合新拟态 | 采用单色、不透明的内容表面与平面信息层。仅按钮、开关、滑杆、旋钮等操作部位允许原生绘制受光边缘和凹凸反馈。进度条保持平面。阴影消失时仍保留文字、形状、位置和焦点 |
| v1 兼容 | 沿用已开放的颜色、材质、部位和状态。效果由已审核的原生绘制能力实现，不增加可执行主题逻辑或任意阴影数组。系统不支持时使用同色实体填充和轮廓，不丢失选中语义。若需要新增可配置部位，先升级契约再启用，不忽略未知字段 |
| 事务 | 已应用值、待提交值、最近成功记录分离。切换期间仍应可访问原界面。准备失败不发布，部分确认或写入失败按新序号恢复。仅渲染外观不得写偏好，旧请求不得覆盖新选择 |

原型的“模拟异常”仅消费下一次有效切换，演示准备失败、窗口确认超时和保存失败。localStorage、定时器和单渲染进程不能证明两端配置解析、进程协调或持久化可靠性。正式分发继续遵循根目录设计约束与第六阶段验收。

第五阶段设计稿 · macOS 与 Windows · 基线 [dev 48eb52a](https://github.com/mokeryes/MiDisplay/tree/48eb52aef1d2fc78e5054d19428184b73d979ba6)

[范围](#scope) · [数据流](#flow) · [设计变量](#tokens) · [配置格式](#format) · [组件映射](#mapping) · [原生渲染](#native) · [动态切换](#switch) · [兼容](#compat) · [异常回退](#fallback) · [验证](#tests)

<a id="scope"></a>

## 1. 系统目标与边界

用户在“控制中心 → 外观与主题”查看预览，点选主题即可应用，无需重启。外观模式可单独选择“跟随系统、浅色、深色”。同一台电脑的托盘、快捷面板、控制中心、独立主窗口和应用自绘浮层共享选择。已配对电脑保留各自的外观。

本文定义拟议的 v1 契约，尚未实现加载器、主题包或切换入口。以现有 Liquid Glass 作为默认主题和兼容基准。首版按随应用分发的声明式主题包设计，所有资源可离线使用。未来的报刊、点阵等风格可以沿用这套接口，但是否可发布须符合届时有效的项目规则。

| 前置文档 | 对主题的约束 |
|---|---|
| [功能清单](UI_INVENTORY.md)与[迁移表](UI_MIGRATION.md) | 100 个核对项沿用原有可用条件和恢复路径。主题不能增删业务能力或伪造成功状态 |
| [信息架构](INFORMATION_ARCHITECTURE.md#states) | 三个快捷页、控制中心目录、对象身份、返回路径与显隐偏好独立于主题。音频三种路由视图保留各自的业务含义 |
| [交互规范](INTERACTION.md#access) | 保留输入优先级、最小可操作区域、快捷键、滚轮策略、物理接缝、读屏语义和系统辅助功能 |
| [组件规范](COMPONENTS.md#contract) | 以 63 个组件的标识和“可定制”列为上限。主题只能传入已声明的视觉参数 |
| [项目规则](../../AGENTS.md)与[设计规范](../../DESIGN.md) | 当前双端遵守 Liquid Glass 与单色极简要求。内容保持清晰，玻璃限浮动控件。禁止指定蓝色、Emoji、商标和原业务素材。配置不能解除这些限制 |

**扩展路径**。新的视觉需求优先通过语义色、排版、间距和已注册样式表达。需要新绘制方式时，先为同一组件定义参数、状态与兼容样式，再分别实现两端原生渲染。需要改变手势、导航或业务数据时，先更新对应上游规范。主题包不得携带脚本、原生插件、事件处理器或可执行表达式。

<a id="flow"></a>

## 2. 数据流与职责

```text
应用内主题目录 ──→ 版本与内容校验 ──→ 已验证主题定义
                                           │
用户选择 + 系统外观 + 辅助功能 + 平台能力 ──→ 样式解析
                                           │
                                    候选主题快照
                                           │
                               原生资源准备与安全切换
                                   ┌───────┴───────┐
                               macOS 适配器     Windows 适配器
                                   └───────┬───────┘
                                  窗口、控件及自绘浮层
```

| 职责 | 输入和输出 | 边界 |
|---|---|---|
| 主题目录 | 从随应用提供的清单读取主题 ID、版本、名称和预览，按 ID 查找资源 | 只认已登记的包。内置保底样式不依赖目录可读 |
| 校验器 | 解析 JSON，检查格式、版本、变量类型、资源与样式权限，返回定义或带字段路径的错误 | 在应用前验证浅深两套配置和所有状态，包括当前未显示的组件 |
| 解析器 | 由主题定义和环境生成不可变的视觉快照 | 不读取设备列表、文件内容、凭据或音频流。角色映射在两端产生一致语义 |
| 切换协调器 | 接受预览、应用、恢复默认和系统变化，分配递增序号，协调准备、提交、保存与恢复 | 每台电脑只有一个提交者。普通视图、预览和后台任务均不能直接写主题偏好 |
| 平台适配器 | 将快照转换成颜色、字体、画刷、材质和图形资源，按窗口与缩放缓存 | 本地创建原生对象。仅在拥有窗口的线程上更新视图 |
| 组件 | 读取当前快照、组件 ID、显示部位和业务提供的状态，绘制并保留原有交互 | 样式更新不发送设置、设备、输入、音频或传输命令 |

**建议的数据对象**。这些是跨端语义名称，无需两端采用相同类名。

- `ThemeSelection` 持有 `themeId` 和 `appearance`。外观枚举为 `system | light | dark`。新用户及无主题记录的旧用户默认 `liquid-glass + system`。
- `ThemeEnvironment` 包含系统明暗、高对比度、减少透明度、减少动态效果、字号缩放、平台材质能力。单个窗口另持有 DPI、显示比例与可用空间。
- `ThemeSnapshot` 包含生效 ID 与版本、解析后的明暗模式、辅助功能覆盖、变量表、组件样式表、资源句柄索引和发布序号。只含可用于展示的数据。预览快照与当前快照分开。
- 主题选择、当前实际渲染、最近一次成功记录分别维护。系统跟随变暗只改变实际渲染，偏好仍为 `system`。局部材质降级不改用户选择。

<a id="tokens"></a>

## 3. 设计变量

### 3.1 分层与优先级

采用“基础值 → 语义变量 → 组件部位”三层。基础值是颜色、尺寸和时间等字面量。组件通过 `color.ink`、`type.body` 等语义名称取值。配置使用扁平键，点号属于键名。只有样式部位可以用 `$` 引用变量，变量之间不得引用。这样可在读取时排除循环、拼写错误和单位混用。

**解析顺序从低到高**。先取内置 `liquid-glass` 的完整默认表，覆盖主题的 `common`，再覆盖选中的 `light` 或 `dark`。按第 5 节解析部位和状态，最后应用系统辅助功能与平台能力限制。高优先级覆盖仅作用于出现的键。数值 0 是有效值时必须保留，不能用真假判断当作缺省。未声明的键继承，显式非法值使候选主题校验失败。

### 3.2 v1 变量字典

表中花括号是同前缀的独立键，默认值按列举顺序给出。颜色均为 sRGB，接受 `#RRGGBB` 或 `#RRGGBBAA`，末两位为不透明度，省略时为 FF。Windows 适配器负责转换为 ARGB。尺寸为逻辑点或 DIP，时长为毫秒。以下是建议的跨端基准，来自现有[Mac 调色板](../../macos/Sources/App/DesignSystem.swift#L7)和 [Windows 调色板](../../windows/UiTheme.h#L144)的共用语义。

| 模式变量 | 浅色默认 | 深色默认 | 用途 |
|---|---|---|---|
| `color.canvas` | #F3F4F6 | #111215 | 页面底色 |
| `color.{ice,silver,mint}` | #E4ECF4、#F1EEEA、#E3F0EA | #17202B、#1B1917、#121F1B | 低对比背景光，不用于控件渐变 |
| `color.{surface,tile,hover}` | #FFFFFFE6、#F4F4F6、#ECEEF2 | #1C1D22EB、#26282F、#2E3039 | 内容容器、内嵌区、悬停 |
| `color.{ink,secondary,muted}` | #111114、#63636A、#9C9CA3 | #F4F4F7、#9C9CA5、#6E6E76 | 正文、次要文字、弱化装饰。重要说明不用 muted |
| `color.{selected,onSelected,focus}` | #111114EB、#FFFFFF、#111114 | #F4F4F7F2、#111114、#F4F4F7 | 选中底、反相字、键盘焦点 |
| `color.{line,rim,shadow}` | #11111412、#FFFFFFE6、#0000000D | #FFFFFF14、#FFFFFF29、#0000005C | 分隔、浮层边缘受光、阴影 |
| `color.{positive,warning,error}` | #1A9E6F、#D97706、#D9480F | #2CC28B、#F59E0B、#F26538 | 状态信号。翡翠绿面积不超过 2%，不作装饰 |
| `color.{positiveText,warningText,errorText}` | #0E6F4E、#9A5200、#B33606 | #2CC28B、#FBBF24、#FF7A52 | 配合图形与文字的可读状态说明 |
| `color.glassFallback` | #FFFFFFC2 | #23252CD6 | 原生玻璃不可用时的浮动层底色 |

| 公共变量 | 格式与默认值 | 限制 |
|---|---|---|
| `type.{title,section,body,caption,number}` | 各为完整对象，字段为 `family`、`size`、`weight`、`tabular`。默认字号 32、20、15、12、26，字重 700、600、400、500、600，默认 system，仅 number 开启等宽数字 | family 为 system、serif 或 mono，依角色映射系统字体。字号 12–64，字重 400、500、600、700，tabular 为布尔值。字体缺字按语言逐字回退，数值保留等宽能力 |
| `space.{inline,row,card,page,section}` | 8、12、14、16、28 | 0–48，不得压缩交互命中区 |
| `radius.{card,hero,well}` | 26、28、9 | 0–40。嵌套半径取外半径减实际内距，下限为 0。圆形与胶囊由控件实际高度计算 |
| `stroke.{thin,focus}` | 0.5、2 | thin 为 0.5–2，focus 为 1–4。按设备比例对齐边缘，焦点环不移动布局 |
| `material.{content,floating,primary}` | solid、glass、inkGlass | content 固定 solid。浮动控件允许 glass 或 solid，主操作允许 inkGlass 或 solid。减少透明度时使用不透明替代 |
| `motion.{feedback,transition}` | 100、200 | 整数 0–400。仅控制视觉过渡，不能改动长按、去抖、紧急收回和网络超时 |
| `icon.family` | outline | outline 或 filled，使用应用内已审核的原创符号集合，缺图回退内置轮廓 |

范围是解析器的类型边界。发布时还须按现行设计规范检查色彩用途、层级和视觉比例。高对比度优先使用系统可辨识的文字、背景、边框和焦点。减少透明度关闭折射与模糊。减少动态效果将非必要过渡归零。主题不得关闭上述保护。

<a id="format"></a>

## 4. 主题包与配置格式

### 4.1 文件和字段

建议源码位于 `themes/<id>/`，构建后由两端以只读应用资源提供。除内置基准外，每包有一个 UTF-8 `theme.json`，可选 `assets/preview-light.png` 和 `assets/preview-dark.png`。预览只用示例数据。主题包内的设计说明不参与运行时解析。当前阶段不创建资源或更改构建流程。

| 字段 | 必填 | v1 规则 |
|---|---|---|
| `schemaVersion` | 是 | JSON 正整数，首版为 1，表示解析格式 |
| `id` | 是 | 与目录名完全一致，1–48 位，匹配 `^[a-z][a-z0-9]*(?:-[a-z0-9]+)*$`。保留 liquid-glass 给内置基准 |
| `version` | 是 | 主题内容版本，三个非负十进制整数，例如 1.2.0。不接受前缀、预发布标记和多余前导零 |
| `minAppVersion` | 是 | 最低应用版本，与 version 同格式，按三段数值比较 |
| `name` | 是 | 非空本地化文本对象，至少提供 zh-CN 与 en。依次匹配系统语言标签、基础语言、en、ID。禁止标记语言 |
| `base` | 是 | 首版增量包固定为 liquid-glass。内置默认表直接编译进应用，无需再引用自己。禁止多层继承 |
| `tokens` | 是 | 必须含 common、light、dark 三个对象，可为空。公共变量只进 common，颜色只进 light 或 dark。省略的键分别继承内置同模式值 |
| `recipes` | 否 | 按第 5 节的样式组统一覆盖部位，默认空对象 |
| `components` | 否 | 以组件规范中的精确 ID 覆盖本组件样式。默认空对象 |
| `previews` | 否 | light、dark 两个可选键，只允许对应的包内固定 PNG 相对路径。缺图使用内置示意图 |

**读取约束**。不接受重复键、注释、尾逗号、非有限数字、未知字段、null、非法枚举或错误的引用类型。JSON 对象键区分大小写，不依赖文件顺序。建议首版限制清单 256 KiB、嵌套 12 层、每张预览 2 MiB 且解码尺寸不超过 2048 × 2048。预览按需解码，路径解析后须位于该包内。拒绝绝对路径、上级跳转、远程 URL、越界链接和外部字体下载。

### 4.2 完整增量示例

以下为基于内置风格的示例包 `themes/quiet-ink/theme.json`。它演示字体、选项组、单个组件和悬停状态的覆盖。未改变的变量继续从内置表取得。示例中的最低版本仅用于演示版本比较，实际发布时填写首个包含该加载器的应用版本。

```json
{
  "schemaVersion": 1,
  "id": "quiet-ink",
  "version": "1.0.0",
  "minAppVersion": "2.8.0",
  "name": { "zh-CN": "静墨", "en": "Quiet Ink" },
  "base": "liquid-glass",
  "tokens": {
    "common": {
      "type.number": { "family": "system", "size": 28, "weight": 600, "tabular": true },
      "motion.transition": 160
    },
    "light": { "color.secondary": "#595960" },
    "dark": { "color.secondary": "#B5B5BC" }
  },
  "recipes": {
    "choice": {
      "slots": { "gap": "$space.inline" },
      "states": { "hover": { "fill": "$color.hover" } }
    }
  },
  "components": {
    "Display-04": {
      "slots": { "gap": "$space.row" },
      "states": {
        "selected": { "fill": "$color.selected", "text": "$color.onSelected" }
      }
    },
    "Base-06": { "slots": { "valueFont": "$type.number" } }
  }
}
```

**预期结果**。Display-04 的间距为 12，未单独覆盖的 Base-05 为 8。浅色未选中的 Display-04 悬停时使用 #ECEEF2，已选中再悬停仍使用选中填充和反相文字。深色时 secondary 为 #B5B5BC。Base-06 的读数字号为 28，滚轮步长不变。开启减少动态效果后 transition 的生效值为 0，保存值仍为 160。

<a id="mapping"></a>

## 5. 样式解析与组件映射

每个组件恰好绑定一个主样式组。样式组是内置的部位白名单和默认值集合，不是可替换的业务组件。组合控件的子控件独立按自身 ID 解析。父容器改色不递归覆盖子控件的独立状态。主题可覆盖明确列出的部位，不能替换原生类、指定事件、插入新按钮或注入平台专有属性。

### 5.1 部位与状态语法

`recipes.<组名>` 和 `components.<组件ID>` 共用一种对象结构。仅允许 `slots` 和 `states` 两个可选对象，至少有一个非空。slots 是“部位名 → $变量名”。states 是“状态名 → 部位覆盖表”。不允许直接填颜色字面量、执行字符串或引用另一个组件。

| 部位 | 接受的变量与默认映射 |
|---|---|
| fill、text、detail、line | 分别默认 color.surface、color.ink、color.secondary、color.line。接受同用途颜色，背景、文本、信号和装饰不可混用 |
| track、indicator、mark | 默认 color.tile、color.ink、color.ink。分别表示轨道、调节指示和几何标记。状态色只用于相应语义 |
| labelFont、valueFont | 默认 type.body、type.number。前者使用非 number 的排版角色，后者只接受 number |
| gap、radius、stroke | 默认 space.inline、radius.card、stroke.thin。只接受各自前缀。嵌套和胶囊服从几何规则 |
| material、icons、duration | 默认 material.content、icon.family、motion.feedback。按样式组限制材质。图标与时长不能改变动作和触发时间 |

**默认与覆盖算法**。以组件注册表声明的主组为准，先加载内置组和组件的静态默认值，再合并主题组 slots、主题组件 slots。接着对当前命中的每个状态依次合并内置状态、主题组状态、主题组件状态。后写只覆盖相同部位。缺项保留上一层值。最后执行辅助功能与平台降级。系统托管区域不接受主题覆盖。

- 状态优先级由低到高为 `hover → pressed → dragging → selected → busy → warning → error → disabled`。只对组件实际拥有的状态求值。disabled 时不进入 hover、pressed 或 dragging。焦点环独立最后绘制，不由主题移除。
- 状态仅可改已开放的 fill、text、detail、line、track、indicator、mark。禁止状态切换改字号、间距、边框宽度或命中区。危险、静音、已连接、锁定和离线等语义由组件输出，保留文字或图形说明。即使状态覆盖隐藏了背景变化也要保留独立的状态标记。
- 内置选项与按钮选中时使用 selected / onSelected 配对。文字和填充同时校验，警告与错误保留对应信号及原因。禁止通过覆盖使关键文字、焦点或选中标识不可见。
- 同名颜色按模式分别解析。对浅深模式、组合状态及高对比度均校验。非法部位、跨类型引用、超出组件“可定制”范围的覆盖都报告完整字段路径。某组件不具备的业务状态不会因主题声明而被创建。

**v1 颜色引用限制**。以下均省略 color 前缀。fill 可用 canvas、surface、tile、hover 或 selected，track 可用 tile、hover 或 line，line 可用 line 或 rim。text 和 detail 可用 ink、secondary 或 onSelected，indicator 与 mark 可用 ink 或 secondary。只有表达相应业务信号时，渲染器才使用 positive、warning、error 和对应 Text 颜色。warning 与 error 状态允许在 mark 或 indicator 中引用同名信号色，在 text 或 detail 中引用对应 Text 颜色。焦点、高对比度和玻璃回退由适配器统一处理。禁止把未授权的颜色映射到信号角色。

### 5.2 样式组白名单

下表“开放部位”以外的绘制细节由原生渲染器负责。对复合组件仅作用于自身外壳。实际可配置集合还须与[组件目录](COMPONENTS.md#catalog)逐项约束取交集。默认内容材质为 solid。只有实际位于浮动控制层的部位允许选择 material.floating 或 material.primary。

| 样式组 | 开放部位 | 默认与限制 |
|---|---|---|
| `surface` 内容分组与列表 | fill、text、detail、line、labelFont、gap、radius | 嵌套区用 tile，卡片间距用 space.card，内容无玻璃 |
| `action` 动作与工具按钮 | fill、text、line、labelFont、gap、icons、material、duration | 只在浮动控制区使用玻璃，常规按钮保留清晰底色 |
| `choice` 设备与选项选择 | fill、text、line、labelFont、gap、icons、duration | 选择状态反相。只改选项外观，不能改变单选或多选 |
| `toggle` 开关 | track、indicator、line、duration | 中性轨道和开关位置表示状态，不能仅以颜色区分 |
| `range` 数值与调音 | track、indicator、line、text、valueFont、stroke、duration | 轨道、调音块与旋钮各保留原有手势及命中区 |
| `field` 输入与录制 | fill、text、detail、line、labelFont、gap、stroke | 仅输入外观，保留安全输入、系统候选与焦点 |
| `status` 读数、提示与诊断 | text、detail、mark、labelFont、valueFont、gap、icons | 保留原因文字，不能改变恢复动作或状态判断 |
| `progress` 进度与结果 | track、indicator、text、detail、valueFont、gap、duration | 状态来自实际任务，不以动画时长推断进度 |
| `native` 系统托管与入口 | text、labelFont、icons | 只作用于应用自绘的说明、按钮或托盘模板图形，系统对话框及菜单部分不覆盖 |
| `chrome` 窗口、导航与菜单 | fill、text、detail、line、labelFont、gap、icons、material、duration | 浮动导航默认 material.floating，侧栏正文与窗口底保持 solid |
| `form` 配置与偏好 | text、detail、labelFont、line、gap、icons | 只改行与步骤说明，派生的系统窗口沿用原生样式 |
| `diagram` 画布、落点与线路 | fill、text、line、mark、stroke、labelFont | 允许标记和线型外观，坐标、接缝、交点与光标输入均保持原值 |
| `overlay` 独立反馈 | fill、text、detail、mark、labelFont、valueFont、material、duration | HUD 容器可用浮动材质，穿透式徽标与边缘不增加背景命中范围 |

**63 个组件的主样式组**。组件链接指向第四阶段的单项契约。组名是配置键，组件 ID 保持原大小写。

| 样式组 | 组件 ID 与用途 |
|---|---|
| `surface` | [Base-01 内容分组](COMPONENTS.md#Base-01)、[Base-03 设置行](COMPONENTS.md#Base-03)、[Shell-06 桌面概览](COMPONENTS.md#Shell-06)、[Shell-07 外观与主题入口](COMPONENTS.md#Shell-07)、[Display-06 配置与绑定列表](COMPONENTS.md#Display-06)、[Peer-02 配对请求与信任列表](COMPONENTS.md#Peer-02)、[File-05 传输任务列表](COMPONENTS.md#File-05)、[Audio-01 混音器摘要](COMPONENTS.md#Audio-01)、[Audio-07 麦克风输入与分发](COMPONENTS.md#Audio-07)、[System-01 权限引导](COMPONENTS.md#System-01) |
| `action` | [Base-02 动作按钮](COMPONENTS.md#Base-02)、[Layout-04 校准会话入口](COMPONENTS.md#Layout-04)、[Peer-04 跨屏控制条](COMPONENTS.md#Peer-04) |
| `choice` | [Base-05 选项组](COMPONENTS.md#Base-05)、[Display-01 屏幕选择器](COMPONENTS.md#Display-01)、[Display-03 画面与控光](COMPONENTS.md#Display-03)、[Display-04 信号源选择器](COMPONENTS.md#Display-04)、[Audio-02 路由视图选择](COMPONENTS.md#Audio-02)、[System-03 亮度键目标](COMPONENTS.md#System-03) |
| `toggle` | [Base-04 开关](COMPONENTS.md#Base-04)、[File-01 共享开关与说明](COMPONENTS.md#File-01) |
| `range` | [Base-06 数值调节器](COMPONENTS.md#Base-06)、[Display-02 屏幕调节组](COMPONENTS.md#Display-02)、[Audio-03 音源与输出调音块](COMPONENTS.md#Audio-03)、[Audio-06 监听转盘](COMPONENTS.md#Audio-06) |
| `field` | [Base-07 编辑字段](COMPONENTS.md#Base-07)、[Base-08 快捷键录制器](COMPONENTS.md#Base-08)、[Display-10 端口编辑与学习](COMPONENTS.md#Display-10)、[Peer-05 键鼠选项](COMPONENTS.md#Peer-05) |
| `status` | [Base-09 状态与数值读数](COMPONENTS.md#Base-09)、[Base-10 行内提示与空态](COMPONENTS.md#Base-10)、[Display-05 屏幕恢复面板](COMPONENTS.md#Display-05)、[Display-09 能力与调光详情](COMPONENTS.md#Display-09)、[Display-11 兼容报告](COMPONENTS.md#Display-11)、[Peer-03 共享显示器卡](COMPONENTS.md#Peer-03)、[Peer-06 输入权限与服务](COMPONENTS.md#Peer-06)、[File-02 待粘贴条](COMPONENTS.md#File-02)、[Audio-08 音频偏好与检测](COMPONENTS.md#Audio-08) |
| `progress` | [Base-11 进度指示器](COMPONENTS.md#Base-11)、[File-06 传输任务行](COMPONENTS.md#File-06)、[System-04 更新面板](COMPONENTS.md#System-04) |
| `native` | [Base-12 确认与选择器](COMPONENTS.md#Base-12)、[Shell-01 常驻图标](COMPONENTS.md#Shell-01) |
| `chrome` | [Shell-02 快捷面板宿主](COMPONENTS.md#Shell-02)、[Shell-03 快捷导航与顶栏](COMPONENTS.md#Shell-03)、[Shell-04 托盘快捷菜单](COMPONENTS.md#Shell-04)、[Shell-05 控制中心导航](COMPONENTS.md#Shell-05) |
| `form` | [Display-07 无线发现与连接](COMPONENTS.md#Display-07)、[Display-08 蓝牙配对向导](COMPONENTS.md#Display-08)、[Layout-02 尺寸与跨屏设置](COMPONENTS.md#Layout-02)、[Peer-01 电脑发现与连接](COMPONENTS.md#Peer-01)、[File-03 接收位置行](COMPONENTS.md#File-03)、[System-02 启动与窗口偏好](COMPONENTS.md#System-02)、[System-05 日志管理](COMPONENTS.md#System-05) |
| `diagram` | [Layout-01 物理排列画布](COMPONENTS.md#Layout-01)、[Layout-05 实屏标尺与接缝](COMPONENTS.md#Layout-05)、[File-04 跨机拖放目标](COMPONENTS.md#File-04)、[Audio-04 场景磁带](COMPONENTS.md#Audio-04)、[Audio-05 触点矩阵](COMPONENTS.md#Audio-05) |
| `overlay` | [Layout-03 屏幕识别卡](COMPONENTS.md#Layout-03)、[Peer-07 光标边缘与拖拽徽标](COMPONENTS.md#Peer-07)、[File-07 传输胶囊](COMPONENTS.md#File-07)、[Audio-09 媒体键与保护 HUD](COMPONENTS.md#Audio-09) |

### 5.3 解析边界与扩展

每个 ID 使用所属组的部位集合。表中列出可接收的视觉输入，原生组件只读取其实际绘制的部位。例如 Shell-01 只取应用自绘图标，Base-12 只取应用内说明与触发器。无原生对应部位时沿用平台绘制，不为使用变量而添加控件。所有子项按自身 ID 取值，嵌套关系见[组件组合示例](COMPONENTS.md#examples)。

| 定制需求 | 实现层 | 何时需要新版本 |
|---|---|---|
| 调整数值字重、内容间距和两套明暗色 | 覆盖 tokens | 随内置包发布即可，无需新绘制逻辑 |
| 只调整信号源与普通选择器的区别 | 覆盖 Display-04，其他 choice 成员不受影响 | 已有部位可表达时无需修改组件 |
| 为某类主题增加新刻度、纸面纹理或专有表盘 | 在两端注册受限的绘制能力，定义对应的降级样式与新字段 | 先扩展规范和渲染器，再提升包所需的格式或最低应用版本。v1 不接受任意渲染器名称 |
| 改变旋钮手势、控制目标或页面布局 | 交互或产品设计 | 不使用主题配置实现，须另行评审 |

<a id="native"></a>

## 6. 原生渲染与资源所有权

### 6.1 macOS

- 在 AppKit 应用层维护单个主题协调器。建议通过可观察状态和 SwiftUI 环境向每个独立窗口注入同一已发布快照。主窗口、菜单栏面板、右键面板和设置不得分别保存一份主题选择。
- 由 [DS.Palette](../../macos/Sources/App/DesignSystem.swift#L7) 适配颜色、字体和尺寸。音频的 [AudioRouterPalette](../../macos/Sources/App/AudioMixerDeckView.swift#L33) 读取同一语义表。以属性更新已有视图，避免将切换序号用作根视图身份并销毁控制器。
- 沿用[现有玻璃能力守卫](../../macos/Sources/App/DesignSystem.swift#L341)。macOS 26 及以上在可用位置使用原生玻璃，旧系统使用填充、边缘和阴影近似。保持 macOS 13 最低目标、双架构及纯 swiftc 构建。AppKit 自绘和 SwiftUI 使用相同的有效外观，不强行给系统授权窗口换肤。
- 识别、校准、光标、音量和传输浮层分别使绘制缓存失效。外观变化不重新注册输入监听，不改窗口级别、点击穿透、屏幕坐标或活动校准会话。

### 6.2 Windows

- 现有[托盘宿主](../../windows/TrayHost.cpp#L811)和 UI 进程分别拥有原生界面。[校准浮层](../../windows/AppState.cpp#L403)在宿主侧创建，[传输胶囊与音量 HUD](../../windows/App.cpp#L345)由 UI 侧管理。两端都要接收主题更新。
- 建议托盘宿主作为唯一提交者，UI 发送主题选择。通过独立、有版本的控制消息传递应用会话标识、请求序号、主题 ID、版本、有效模式和辅助功能标志。双方依据同一只读包独立构建资源并确认。此为新增接口设计，现有 [TrayProtocol](../../windows/TrayProtocol.h#L457) 未因此改动。
- 不把主题 JSON、字体对象、原生指针或大图片加入高频业务快照。宿主只常驻托盘和覆盖层所需的轻量数据。UI 晚启动或重连时读取当前完整主题描述，不能依赖上次增量通知。
- 由 [UiPalette](../../windows/UiTheme.h#L14) 和 [LiquidGlass](../../windows/LiquidGlass.h#L120) 适配 WinUI 控件。主面板、设置、右键菜单、混音器通过既有或补充的外观更新入口重绘。Win32 自绘窗口按当前屏幕 DPI 重建相关画刷与位图，不能重启输入服务或托盘进程。
- UI 线程处理视图更新，宿主控制线程不等待绘图完成或执行阻塞式回调。主题解析与预览解码不得占用音频回调、键鼠钩子或实时传输线程。

### 6.3 资源与一致性

资源缓存按主题 ID、主题版本、有效模式、辅助功能、字号、显示比例和渲染能力区分，禁止跨窗口误用线程绑定的对象。仅保留活动快照、切换期间的候选与必要的上次资源。隐藏窗口再次显示前先对齐最新序号。旧资源在最后一个使用者释放后清理。预览离开视口后可以回收。

双端对比以组件部位、状态含义、有效变量与动作一致为准。系统字体字形、模糊算法、原生菜单和窗口阴影允许平台差异。校准标尺与物理屏幕的实际映射不能因字体、边框或 DPI 变化漂移。

<a id="switch"></a>

## 7. 一键切换与预览

**入口**。Shell-07 展示当前主题、候选缩略图、独立的外观模式选择及“恢复默认”。点“预览”只打开本地示例，可看浅深两种模式，关闭不写入配置。点主题卡或预览内“应用”触发一次切换，不追加确认框。点当前已生效的同一版本与模式不重复构建。“恢复默认”只恢复 liquid-glass 和 system，不清除其他设置。

| 阶段 | 协调动作 | 用户可见结果 |
|---|---|---|
| 1. 请求 | 分配递增序号，记录选择和当前成功快照，合并重复事件 | 原主题保持可用，目标卡显示准备中 |
| 2. 准备 | 校验包、解析两套模式、准备当前模式的原生资源。已连接的渲染端确认可用 | 校验失败立即停在原主题，失败卡显示原因 |
| 3. 等待安全时机 | 若拖动、录制、输入法组合、系统确认或校准捕获仍在进行，推迟会破坏这些操作的提交。重新核对请求与环境 | 显示“当前操作结束后应用”，允许取消待处理请求，不中断当前操作 |
| 4. 提交 | 发布同一序号的完整快照，各端在自己的下一次安全绘制时整体替换，禁止逐字段修改当前表。显式检查已连接端提交结果 | 页面和任务保持原位。跨进程允许绘制时序不同，不允许单个窗口混用两代资源 |
| 5. 确认与保存 | 全部参与端成功后，写入一份带版本的成功记录。确认持久化结果后才标记为已应用，清理旧资源 | 更新选中标记，读屏只播报一次结果。任一步失败进入第 9 节 |
| 6. 系统外观变化 | 跟随系统时重新解析有效模式。固定浅深模式仍响应辅助功能与 DPI。按窗口刷新必要资源 | 不重写主题 ID 或主动切回跟随系统 |

**并发规则**。准备和等待期间仅最新请求有资格提交。旧请求返回时释放其候选资源，不更新界面或保存偏好。提交已经开始后先完成该轮确认或回滚，再处理最后一项新请求。回滚也分配新的发布序号，忽略旧确认。Windows 跨进程确认按会话和序号匹配，等待有界，超时转失败。建议按准备和提交两个阶段分别设置确认超时，只统计已发出的跨进程请求，用户尚未完成的拖动和校准不计入。预览使用独立序列，不得覆盖正在应用的选择。

**保持状态**。切换前后检查当前页、来源、滚动锚点、有效焦点、未提交草稿、展开项和当前设备。能原位刷新时不重建视图。必须重建时按稳定对象身份恢复。设备在切换期间离线，以最新业务状态为准。不得用旧主题快照恢复设备值、信任关系、麦克风接收目标、传输进度或音频路由。

<a id="compat"></a>

## 8. 版本与持久化

| 版本维度 | 负责范围 | 兼容规则 |
|---|---|---|
| schemaVersion | 包的字段、语法与类型 | 只处理已支持版本。未来格式由显式迁移器转换成新内存对象再完整校验。高于支持范围时禁用，不猜测字段含义 |
| version | 同一主题的内容修订 | ID 稳定，名称可本地化。相同 ID 与版本不能分发不同内容。新版本使旧缓存失效，升级后再校验 |
| minAppVersion | 所需组件及原生能力 | 按应用运行版本判断。无法取得必需能力时禁用，不可跳过未知组件或映射成相近控件 |
| 组件目录 | ID、部位和默认映射 | 新增组件须随应用提供完整默认样式，旧主题自然继承。重命名由显式别名迁移，旧 ID 与新 ID 同时出现视为冲突。移除或改变既有部位含义需升级格式或提供迁移 |
| recordVersion | 本机主题偏好的序列化 | 与主题包版本独立。旧应用无法理解的记录保留原值，先使用内置默认，不覆盖未来版本数据 |

**建议成功记录**。由 [Mac 用户偏好](../../macos/Sources/Core/Config.swift#L466)或 [Windows 现有用户配置层](../../windows/Config.cpp#L85)保存一份独立记录，避免将模式、ID 与成功版本分散写入。下例为从默认切换到示例主题后的记录。

```json
{
  "recordVersion": 1,
  "active": { "themeId": "quiet-ink", "version": "1.0.0", "appearance": "system" },
  "previous": { "themeId": "liquid-glass", "version": "1.0.0", "appearance": "system" }
}
```

- 记录中的 version 是上次验证成功的包版本，不是永远锁定的版本。首次安装可没有 previous。记录不保存原生对象、主题全量 JSON、预览缓存或其他业务设置。
- 首次升级没有记录时直接使用默认值。已有记录先找同 ID 的随应用版本，版本变化后重新按当前格式完整验证。应用降级时只使用当前应用能理解的包。失败尝试 previous，禁止把不同包版本的字段拼接成一个主题。
- 目录按 ID 唯一，重名条目全部隔离。任何包不能遮蔽内置默认。若后续允许移除主题，删除当前主题前先成功切回默认。缺失的包不静默下载。
- 切换记录由唯一写入者一次替换，写入失败保留旧记录。若持久化层无法承诺断电一致性，启动时必须重新校验并防止损坏记录导致启动失败。临时回退不擅自改写用户选择。

<a id="fallback"></a>

## 9. 异常回退与恢复

回退按影响范围处理。可替代的绘制能力在本地降级，配置错误拒绝整个候选。进入异常路径时保持输入、音频、文件、信任、屏幕恢复与更新逻辑正常运行。

| 条件 | 处理 | 用户反馈与恢复 |
|---|---|---|
| 预览缺图、损坏或过大 | 仅替换缩略图，仍校验主题本身 | 允许查看内置示意图，避免显示真实桌面 |
| 缺字、无玻璃能力或减少透明度 | 系统字体逐字回退，浮动层改为兼容绘制或不透明底。保留对比度与焦点 | 继续使用该主题，不反复提示 |
| 未声明可选样式或某端没有该功能 | 缺样式继承基准。没有业务能力的组件不创建 | 不新增无效按钮或占位操作 |
| 格式损坏、未识别字段、无效引用、非法配色或目录冲突 | 不发布候选快照。保留当前有效主题 | 显示主题不可用及简明原因，可选择其他主题 |
| 版本超前、缺少必需能力 | 禁用不兼容条目，保持应用可启动 | 提示所需应用版本或不支持的格式，保留默认主题 |
| 准备失败、进程断开或确认超时 | 尚未发布则丢弃候选。已部分发布时以新序号恢复所有可达端，重连端先获取最终状态 | 提示未应用，提供重试与恢复默认。禁止为换肤重启托盘宿主 |
| 保存失败 | 恢复切换前验证成功的快照，保留原成功记录。若恢复也失败，启用内置默认 | 明确“主题设置未保存”，不显示已持久化的成功状态 |
| 启动时 active 不可用 | 尝试可验证的 previous，再用内置默认。若整个记录不可解析，直接用内置默认 | 一次性提示回退及原因，允许重新选择 |
| 某主题反复导致首次绘制失败 | 对该 ID 与版本停止本次启动的自动重试。建议在首次发布前另写待验证标记，成功绘制后清除。异常退出留下同一标记时，下次绕过该候选 | 保留原成功记录，提供手动重试。未完成的首次绘制不直接判定为主题损坏 |
| 默认资源也不可加载 | 直接使用编译内置的最小单色样式和系统字体，不经主题包解析器 | 保留控制中心、屏幕恢复、跨屏收回、诊断、重置和退出入口，禁止递归回退 |

诊断只记录阶段、包 ID、格式与内容版本、平台、字段路径、错误类别、发布序号和最终回退层级。不得写入文件内容、绝对用户路径、配对信息、原始配置值或剪贴板内容。相同故障合并提示，不能在每帧绘制时反复尝试加载。

<a id="tests"></a>

## 10. 双端验证计划

这些是后续实现的验收条件。继续执行[第三阶段的交互走查](INTERACTION.md#tests)和[第四阶段的组件验收](COMPONENTS.md#review)，并补充以下主题专项。

| 编号 | 输入或操作 | 两端共同期望 |
|---|---|---|
| TH01 | 首次安装、无主题偏好的旧版升级 | 默认主题跟随系统，旧的面板显隐、设备配置和音频视图不变 |
| TH02 | 解析第 4 节示例，切换浅色、深色和减少动态效果 | 与示例预期值逐项一致。对比解析后的变量与部位，不要求截图逐像素相同 |
| TH03 | 遍历全部组件 ID，故意加入未知部位、错误类型与非法状态 | 每个 ID 只属于一个主组，基准定义完整，错误候选在提交前被拒绝 |
| TH04 | 注入重复键、高版本格式、畸形颜色、错误路径和损坏预览 | 严格区分整包拒绝和局部预览回退，原偏好不变 |
| TH05 | 连续请求多个主题，模拟旧结果迟到、取消预览和系统明暗变化 | 最终仅最新有效选择生效，预览不覆盖真实偏好 |
| TH06 | 在音量拖动、文本组合、快捷键录制、风险确认及实屏校准期间切换 | 安全时机前不破坏交互，之后恢复有效焦点与设备身份，校准坐标不变 |
| TH07 | 跨机拖放、并行传输、混音和收音时改变外观 | 不新增业务命令，不改变传输状态、输出接线、收音对象和权限 |
| TH08 | Mac 最低支持系统和具备原生玻璃的系统，Win 高对比度、不同 DPI 与跨屏移动 | 兼容材质、文本、焦点、浮层定位和命中区均可用 |
| TH09 | Windows 宿主与 UI 分别模拟准备失败、提交超时、UI 重连 | 所有可达窗口回到同一有效版本。重连后先同步，不阻塞音频与输入 |
| TH10 | 模拟写入失败、版本回退、缺失主题、损坏记录与启动中断 | 按第 9 节恢复，不出现启动循环，用户仍能恢复默认 |
| TH11 | 反复预览、切换、打开和关闭多个窗口 | 缓存按代释放，不累积订阅、计时器、画刷或窗口，不持续增加常驻资源 |
| TH12 | 使用键盘、读屏、高对比度与减少动态效果操作主题入口 | 读出实际与待应用主题，焦点可见，取消不应用，失败后可恢复 |

下一阶段的开发指南可直接引用上述变量表、样式组白名单、配置示例和失败用例。发布前仍须验证实际包、两端原生渲染及完整交互路径。本文件不代表运行时已经通过这些测试。
