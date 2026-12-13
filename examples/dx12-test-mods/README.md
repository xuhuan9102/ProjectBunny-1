# 绝区零 DX12 直绑测试模组

这两个包适用于 `codex/dx12-remove-legacy-draw-srv` 分支，测试代码版本为 `9e5d5d65`。可以单独安装，也可以一起测试。

| 测试包 | 下载大小 | 角色激活后的操作 |
| --- | ---: | --- |
| [蕾米埃尔 · 赛车女郎](./Remielle-RaceQueen-DX12.zip) | 20.06 MiB | ↑ 切换翅膀 |
| [挽昼 0](./Wanzhou-0-DX12.zip) | 69.81 MiB | Alt + Home 打开面板，小键盘 1、2、3 切换衣装 |

## 安装

1. 备份已有模组和 `d3dx.ini`。将选中 ZIP 内的 `Mods` 文件夹合并到 `ZZMIDX12` 目录。已有同一角色的旧版时，先将旧版移出加载目录。
2. 使用 `include_recursive = Mods` 时，解压后即可加载。手动加载时，将选中模组对应的行各添加一次到 `d3dx.ini` 已有的 `[Include]` 段。
3. 配好此分支的 DX12 DLL 以及 `dxcompiler.dll`、`dxil.dll` 后启动游戏。仅更新模组文件时按 F10 重载。切换 DLL 或预留槽位设置后重启游戏。

```ini
; 蕾米埃尔需要以下两行
include = Mods\PR19_Remielle_RaceQueen_DX12\port_direct.ini
include = Mods\PR19_DirectSkinProducers.ini

; 挽昼需要以下一行
include = Mods\Wanzhou_0_DX12\Wanzhou.ini
```

蕾米埃尔包采用直绑版本，停用旧的 `port_v2.ini` 可避免重复绘制。共享采集配置只保留该角色的入口。已使用同名共享配置时，合并相同着色器哈希下的采集命令，保留已有角色的入口。

挽昼的按键说明和转换范围见包内的 `Mods/Wanzhou_0_DX12/README.md` 与 `Report/Compatibility.md`。透明材质、物理及交互有移植限制。

挽昼配置已开启索引及姿态校验结果复用。同一录制中输入版本一致时可复用校验结果，输入变化后重新校验。

## 测试设置

测试时使用以下选项。按所在分节更新已有配置，避免重复声明。

```ini
[System]
reserve_direct_draw_slots = 1
reserve_direct_draw_slot_count = 512
recording_buffer_pool_mib = 512

[DX12Gates]
mod_draw_srv = 1
mod_draw_srv_direct = 1
mod_draw_srv_direct_strict = 1
descriptor_logical = 0
descriptor_mirror = 0
```

## SHA-256

```text
700f1583584ed41c59952c2be97a81c696b3147e6b6c73d747c0d46b467255fe  Remielle-RaceQueen-DX12.zip
1f305ac5d77bd84ff92a839be142f6d28237dfbd5f385197dca48961dfffba0a  Wanzhou-0-DX12.zip
```
