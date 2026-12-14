---
name: projectbunny-dx12-mcp
description: 使用 ProjectBunny DX12 MCP 查找游戏进程、核对 IB/VB 狩猎和 F8 资源、按绘制或派发抓取缓冲及 DDS，定位上传、Morph 输出和闪退。适用于加载 ProjectBunny DX12 DLL 的 Windows 游戏。
---

# ProjectBunny DX12 MCP

优先调用已挂载的 `dx12_*` 工具。未挂载时用 [stdlib 客户端](scripts/dx12.py) 调用当前 ProjectBunny 检出的 `scripts/dx12-mcp.py`。客户端使用实时 schema 和仓库代码，同一套调用可以跟随源码更新。DX11 工作使用 `projectbunny-dx11-mcp`。

## 确认目标与能力

- 用 `dx12_discover` 找到新进程。随后传发现结果的完整 `target_id`，同一次抓取、追踪和字节分页保持目标一致。DLL 替换后，以新进程的 `dx12_status` 验证模块和 Present 推进。
- 游戏需要允许 `[System] mcp_enabled = 1`。先用 `dx12_status`、`dx12_stage_gates` 和 `dx12_hotkeys` 看目标状态。未推进 Present 时先查状态或日志，暂缓重复按键。
- `[DX12Gates]` 中启用 `capture_descriptor_inventory = 1`、`descriptor_history = 1`、`descriptor_heap = 1` 可从启动记录槽位，同时使用直绑配置。用 `full_frame_bindings` 判断完整 F8 是否可用。F10 能重载配置，设备启动前错过的旧槽位需要重启才能补齐。

```powershell
$repo = 'C:/path/to/ProjectBunny'
$dx = Join-Path $repo 'skills/projectbunny-dx12-mcp/scripts/dx12.py'
python -B $dx --workspace $repo list --tool dx12_capture
python -B $dx --workspace $repo call dx12_discover
'{"target_id":"PID:START_ID"}' | python -B $dx --workspace $repo call dx12_status -
```

从源码检出直接运行以上脚本。需要将技能装入 Codex 时，可把整个技能目录复制到 Codex 的 skills 目录，并用 --workspace 指向源码检出。

服务配置直接运行 `python <仓库>/scripts/dx12-mcp.py stdio`。需要保持桥会话时，用 `session` 输入逐行 JSON，例如 `{"tool":"dx12_capture_status","arguments":{"target_id":"PID:START_ID"}}`。工具名和参数以 `list --tool <name>` 为准。

## 狩猎与 F8

- IB 搜索以几何范围为单位。用 `dx12_hotkey` 的 `next_indexbuffer`、`previous_indexbuffer` 和 `done_hunting`，用 `dx12_hunting` 回读。每轮固定序号，到首尾循环。缺席槽保留序号，清除选择后重新积累当前场景候选。定位同一几何时同时核对 IB、FirstIndex、IndexCount、BaseVertex 和实例；同一范围可以有多条渲染通道。
- 全绑定抓取先确认没有进行中的任务，按需启用 Hunting，再调 `dx12_capture(require_full_bindings=true)`。`metadata_only=true` 适合先看调用与绑定。直绑缺少完整槽位时，普通 F8 仍能捕获原生地址和上传。只追一个生产目标时用 `upload_resource`，再按资源、调用或狩猎哈希查 `dx12_frame_uploads`。
- 等 `dx12_capture_status` 进入 `ready`，核对新目录和 `FrameAnalysisComplete`。分页使用 `dx12_frame_timeline`、`dx12_calls`、`dx12_bindings`。数据文件以实际存在的 `artifact` 或 `file` 为准。抓帧结束后再次确认 Present 前进。已知目标在抓帧后闪退时，先保存完成清单和崩溃证据，查明是否同一崩溃栈再重试。
- `BindIA.pso` 和 `slot` 可对照 `IaInputElement`。用 `BindResource.view_format` 区分实际视图格式和资源分配格式。用 `DrawHuntIdentity` 跨清单关联狩猎与调用；检查有效索引范围和实际着色器寄存器。遇到 Morph 时，同时核对生产调度的输入、权重和输出，再将输出关联到绘制读入的 VB 或 SRV。混合后的增量只能证明当前状态，独立形态键和原骨架层级需要另外的证据。

## 定点回读与故障定位

- 一次只启用同一目标上的一个定点回读。用 `dx12_live_capture` 或 `dx12_live_texture_capture` 按 shader、elements、slot、space 和 stage 缩小范围。查 `dx12_live_capture_status`，按字节分页读完再发下一个任务。状态或队列归属无法证明时保留原因，改查 F8 清单或生产点。
- 回溯上传用 `dx12_resource_trace`、`dx12_resource_trace_chain`。trace 会话沿用同一桥和 `trace_id`。诊断闪退时比较转储栈、驱动事件与抓帧完成时间。大型完整抓帧之后的渲染行为需实机验收。
- 详细字段以仓库的 `usage/dx12/mcp.md` 和 `usage/dx12/frame-analysis.md` 为准。实施部署、改配置或启停游戏时沿用当前任务授权。
