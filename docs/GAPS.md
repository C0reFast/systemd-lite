# 与标准 systemd 的行为差异

本文逐项列出 systemd-lite 与标准 systemd 的已知行为差异。对照基准为
systemd 257 及 `vendor/systemd` 固定版本源码（版本记录见
`vendor/REVISION`）；行为断言以真实 systemctl/busctl 黑盒验证为准。
已实现的契约见 [COMPATIBILITY.md](COMPATIBILITY.md)，本文只记录尚未
对齐的部分，每项标注代码位置以便核对。

差异分三类：

- **非目标**：明确不实现（cgroup、沙箱、journald 等）。解析时按设置
  警告一次并忽略，unit 保持可加载。
- **简化**：功能已实现，但语义弱于上游。
- **缺失**：上游存在、systemd-lite 完全没有的可观察行为。

## 1. 进程环境（systemd.exec(5)）

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| 管理器自身环境的继承 | 系统 scope 不继承（白名单 + `PassEnvironment=`）；用户 scope 整体继承 | 两种 scope 都整体继承 `environ`（manager.c `unit_spawn` 子进程分支 `merged = strv_env_merge(environ, env)`），系统 scope 下子进程可见的管理器变量远多于上游的精选集合 | 简化 |
| `PassEnvironment=` | 系统 scope 下决定哪些管理器变量传入 | 解析并读取，但因上一条整体继承而实际无效果 | 简化 |
| `$PATH` | 管理器固定值（系统 scope 为 `/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin`，用户 scope 可由发行版配置） | 继承管理器自身 `$PATH`，不做固定化 | 缺失 |
| `$LANG` 及 locale | 管理器配置生成 | 仅继承 | 简化 |
| `$USER/$LOGNAME/$HOME/$SHELL` | 按运行用户 passwd 生成（含 `User=` 切换后），管理器环境块优先 | 已对齐：unit 赋值 > 管理器环境 > passwd 生成；`User=` 时按目标用户生成并覆盖继承值（manager.c `unit_build_environment`） | — |
| `$INVOCATION_ID` | 每次调用随机 ID | 未生成 | 缺失 |
| `$MANAGERPID`（用户 scope） | 管理器 PID | 未生成 | 缺失 |
| `$SYSTEMD_EXEC_PID` | exec 成功的进程 PID | 未生成 | 缺失 |
| `$JOURNAL_STREAM` | stdout 接 journal 时给出 dev:ino | 未生成（无 journald 集成） | 非目标 |
| `$MAINPID`（ExecStop/ExecStopPost 中） | 主进程 PID | 未注入 | 缺失 |
| `$SERVICE_RESULT/$EXIT_CODE/$EXIT_STATUS`（ExecStopPost 中） | 服务结果与退出码 | 未注入 | 缺失 |
| `$WATCHDOG_PID/$WATCHDOG_USEC` | `WatchdogSec=` 启用时 | 未生成（watchdog 非目标） | 非目标 |
| `$RUNTIME_DIRECTORY` 等目录变量、`$CREDENTIALS_DIRECTORY` | 对应 `*Directory=`/`LoadCredential=` 启用时 | 未生成（目录/凭据管理非目标） | 非目标 |
| `$TERM` | `TTYPath=` 等场景 | 未生成 | 非目标 |
| `DefaultEnvironment=` | 管理器配置的全局环境块 | Manager `SetEnvironment`/`UnsetEnvironment`/`UnsetAndSetEnvironment` 与 `systemctl set-environment/show-environment` 已实现（dbus.c `method_set_environment`、manager.c `manager_environment_modify`）；`DefaultEnvironment=` 配置文件键仍警告忽略 | 简化 |
| `%h/%U/%G` 说明符 | 按运行用户解析 | 已按运行用户（`User=` 或管理器 euid）的 passwd 条目解析（unit.c `unit_specifier_printf`） | — |
| 说明符集合 | 完整集（`%a %b %m %H %l %s %v %T %V %C %L %S %E %y %f` 等） | 仅 `%n %p %N %i %j %t %h %U %G %%`；未知说明符按设置警告忽略 | 简化 |

已对齐（不再列为差异）：`Environment=` 加载时展开说明符、`$VAR` 字面
量、Exec* 参数 `$VAR` 展开、`:`/`@`/`-`/`;` 前缀与多命令串行、
`WorkingDirectory=` 说明符与 `~`（passwd home，`-` 容忍 ENOENT/EACCES）、
用户 scope `XDG_RUNTIME_DIR` 与 `DBUS_SESSION_BUS_ADDRESS` 传播、
`NOTIFY_SOCKET`/`LISTEN_*` 注入。

## 2. 依赖与 job 语义（systemd.unit(5)、src/core/transaction.c）

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| `Requires=` 停止传播 | 显式停止或重启被依赖的 unit 时传播到依赖方 | 启动失败的处理见 COMPATIBILITY.md；显式停止或重启尚未通过 `Requires=` 传播 | 简化 |
| `Requisite=` | 要求依赖已 active，否则立即失败 | 按 `Requires=` 处理（config.c 表项） | 简化 |
| `RequiresOverridable=` | 历史别名，弱 requires | 按 `Requires=` 处理 | 简化 |
| `BindsTo=` | 依赖停止/失活时本 unit 跟着停止 | 只在启动闭包中等同 Wants，无停止跟随 | 简化 |
| `Upholds=` | 持续保持依赖处于活动状态 | 警告忽略 | 非目标 |
| `StopWhenUnneeded=` | 无被需要时自动停止 | 解析存储但无自动停止逻辑 | 简化 |
| `OnFailure=/OnSuccess=`、`FailureAction=` 等 | 触发/动作 | 警告忽略 | 非目标 |
| `PropagatesReloadTo=/ReloadPropagatedFrom=/StopPropagatedFrom=` | reload/stop 传播 | 警告忽略（`PartOf=` 的 stop 传播已实现） | 非目标 |
| `DefaultDependencies=` | 默认注入 sysinit/shutdown 等依赖 | 解析存储，但不注入任何默认依赖；无 sysinit/basic/shutdown 隐含拓扑 | 简化 |
| Job mode | `replace/fail/replace-irreversibly/isolate/ignore-dependencies/ignore-requirements/triggering` 各有语义 | 全部校验接受，但一律按 replace 处理（dbus.c `unit_method_start_generic`、job.c 合并表）；`isolate` 不停止其余 unit，`ignore-dependencies` 仍启动依赖 | 简化 |
| 事务原子性 | 整个事务先验证后应用，失败回滚 | 无事务验证；启动闭包逐个标记，失败不回滚 | 简化 |
| `JobTimeoutSec=` 等 | job 级超时 | 警告忽略（只有 start/stop 超时） | 非目标 |
| `AllowIsolate=/IgnoreOnIsolate=` | isolate 控制 | 警告忽略 | 非目标 |
| `CollectMode=` | GC 策略 | 瞬态 unit 经 `StartTransientUnit` 的 `CollectMode` 属性已生效（manager.c `unit_may_gc`）；unit 文件中的 `CollectMode=` 仍警告忽略（config.c 表项） | 简化 |
| `StartLimitAction=` | 触发动作 | 警告忽略（start-limit 判定本身已实现，`Result=start-limit-hit`） | 非目标 |

## 3. 服务执行（systemd.service(5)）

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| `Type=notify-reload` | reload 时向服务发 SIGHUP 并等 `RELOADING=1/READY=1` | 与 `notify` 同型（config.c `parse_service_kind`）；reload 只跑 ExecReload，不发 SIGHUP、不等待协议 | 简化 |
| `Type=dbus`（`BusName=`） | 以总线名出现判定就绪 | 已实现（dbus.c `bus_unit_watch_name`）；依赖管理器已连上消息总线，无总线时启动超时 | — |
| `Type=idle` | 延迟到其他 job 完成 | 未列入表，按未知键警告忽略后默认 simple | 缺失 |
| `ExecCondition=` | 条件命令 | 已实现（1..254 跳过、255/异常失败）；`SuccessExitStatus=` 仍不支持 | — |
| `ExitType=cgroup` | 以 cgroup 空判定退出 | 无 cgroup，仅主进程 | 非目标 |
| `Restart=on-watchdog` | watchdog 超时触发 | 策略解析，但无 watchdog，永不触发 | 非目标 |
| `on-abnormal` vs `on-abort` | 信号集合不同（abnormal 含 timeout/watchdog/coredump；abort 仅未捕获信号） | 两者均按非正常退出（被信号终止）处理（manager.c `restart_policy_matches`），timeout 不触发 on-abnormal | 简化 |
| `RestartMode=debug`、`RestartSteps=/RestartMaxDelaySec=` | 指数退避等 | 警告忽略，固定 `RestartSec=` | 非目标 |
| `RestartPreventExitStatus=/RestartForceExitStatus=/SuccessExitStatus=` | 退出码分类 | 警告忽略；成功恒为 exit 0 | 简化 |
| `TimeoutSec=` | 同时设置 start+stop 超时 | 解析但丢弃（config.c 表项 data 为 0），需分别写 `TimeoutStartSec=/TimeoutStopSec=` | 简化 |
| `TimeoutAbortSec=/TimeoutStartFailureMode=/TimeoutStopFailureMode=` | 超时细节 | 未列入表/忽略；超时一律 SIGKILL 主进程 | 简化 |
| `RuntimeMaxSec=/RuntimeRandomizedExtraSec=` | 运行时限 | 警告忽略 | 非目标 |
| `WatchdogSec=` | 心跳监督 | 警告忽略 | 非目标 |
| `KillMode=/KillSignal=/RestartKillSignal=/SendSIGKILL=/SendSIGHUP=/FinalKillSignal=/SameProcessGroup=` | 停止信号策略 | 已实现四种 KillMode 与全部信号开关（config.c `parse_kill_mode`/`parse_signal_setting`、manager.c `unit_kill_context`）。无 cgroup，control-group 语义以子进程 `setsid()` 后的进程组 + `/proc` 后代遍历近似（manager.c `unit_kill_group`）：既脱离进程组又被 reparent 到管理器之外的进程无法找到，该逃逸场景仍为缺口；`WatchdogSignal=` 无 watchdog，仅导出默认 SIGABRT | 简化 |
| `PIDFile=` 安全校验 | 校验属主/符号链接链 | 读取并 `kill(pid,0)` 存活校验，无属主校验 | 简化 |
| `User=/Group=` | 完整凭据切换（initgroups、PAM 可选） | `setgroups(0)+setgid+setuid`（manager.c），无 supplementary groups 按目标用户初始化、无 PAM；passwd/group 查询仅读 `/etc/passwd`、`/etc/group`（src/user-util-lite.c），不走 NSS（静态二进制不得 dlopen NSS 模块，发行版 nsswitch 的 sss 模块在精简镜像中缺失会令 glibc SIGFPE） | 简化 |
| `SupplementaryGroups=/DynamicUser=` 等 | 支持 | 未知键忽略/非目标 | 非目标 |
| `UMask=/Nice=/Limit*=/IOScheduling*=/CPUScheduling*=` | 进程属性 | 警告忽略，继承管理器值 | 非目标 |
| `StandardOutput=/StandardError=` | journal/file/fd 等重定向 | `StandardError=null` 已实现；瞬态 unit 的 `StandardInput/Output/ErrorFileDescriptor`（`systemd-run --pipe`）已实现（dbus.c `transient_set_property`、manager.c `unit_spawn`）；其余值警告忽略，子进程继承管理器 stdio | 简化 |
| `RootDirectory=/RootImage=`、`MountAPIVFS=` | chroot/镜像 | 警告忽略 | 非目标 |
| 沙箱设置（`PrivateTmp=`、`ProtectSystem=`、`SystemCallFilter=`、`CapabilityBoundingSet=`、`NoNewPrivileges=` 等） | 命名空间/seccomp/caps | 警告忽略，进程不受限 | 非目标 |
| `OOMPolicy=/OOMScoreAdjust=` | OOM 策略 | 警告忽略 | 非目标 |
| `FileDescriptorStoreMax=` + `FDSTORE=1` | fd 存储 | 警告忽略；notify 附带的 fd 直接关闭（manager.c `manager_dispatch_notify_fd`） | 非目标 |
| `ExecSearchPath=` 与可执行查找 | 固定 PATH 语义 | 已实现搜索路径，但基准是继承的 `$PATH`（见 §1） | 简化 |
| `NotifyAccess=` 归属 | cgroup 精确归属 | PID 匹配 + 父链回溯（≤16 层）启发式（manager.c `manager_find_unit_by_pid`）；无 cgroup 隔离，同 UID 进程可伪造归属 | 简化 |
| `sd_notify` 协议 | `READY/RELOADING/STOPPING/STATUS/MAINPID/WATCHDOG/EXTEND_TIMEOUT/FDSTORE/BARRIER` | 支持 `READY`、`RELOADING`、`STOPPING`、`STATUS`；`MAINPID=`、`WATCHDOG=1`、`EXTEND_TIMEOUT_USEC=`、`FDSTORE=` 不处理 | 简化 |
| `Sockets=` 反向绑定 | socket 单元 `Service=` 与 service `Sockets=` 等价 | 已实现两者；`Accept=yes` 解析并影响限流参数，但不 fork 每连接实例（无 `foo@.service` 模板实例化），实际按 Accept=no 运行 | 简化 |

## 4. Socket / Timer / Path 单元

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| `ListenFIFO=` | FIFO 激活 | 解析但 `socket_listen_type` 返回不支持，警告忽略（manager.c） | 简化 |
| `ListenNetlink=/ListenSpecial=/ListenMessageQueue=/ListenUSBFunction=` | 支持 | 未知键忽略 | 非目标 |
| `Accept=yes` | 每连接 spawn 模板实例 | 见 §3 最后一行 | 简化 |
| `SocketUser=/SocketGroup=/SocketMode=`（属主部分） | chown 监听路径 | mode 已实现；User/Group 警告忽略 | 简化 |
| `BindIPv6Only=/FreeBind=/ReusePort=/PassCredentials=/PassSecurity=` 及各类 sockopt | 支持 | 警告忽略 | 非目标 |
| `FlushPending=/DeferAcceptSec=/KeepAlive*=/Priority=/Mark=/IPTOS=` 等 | 支持 | 未知键忽略 | 非目标 |
| `MaxConnections=/MaxConnectionsPerSource=` | 连接上限 | 未知键忽略（只有事件源限流 15/2s、150/2s） | 非目标 |
| `TriggerLimitIntervalSec=/TriggerLimitBurst=` | 触发限流可配 | 未知键忽略，限流参数硬编码 | 简化 |
| Timer `OnCalendar=` | 完整日历语法 | 用 vendor calendarspec 解析，已对齐 | — |
| Timer `RandomizedDelaySec=` | 在触发时间上追加随机延迟 | 解析并通过 D-Bus 暴露配置值，但 manager.c 的 `timer_arm` 计算触发时间时未使用该值 | 简化 |
| Timer `WakeSystem=/OnClockChange=/OnTimezoneChange=/FixedRandomDelay=` | 支持 | `WakeSystem=` 警告忽略，其余未知键忽略 | 非目标 |
| Path `PathExistsGlob=` | glob 匹配 | 已实现（inotify + glob） | — |
| Path 触发语义 | `DirectoryNotEmpty=` 等电平/边沿区分 | 已实现五类；inotify 限流 15/2s 硬编码，上游 `TriggerLimit*` 不可配 | 简化 |

## 5. Unit 加载与安装

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| 条件/断言（`ConditionPathExists=`、`AssertPathExists=` 等） | 不满足则跳过（condition）或失败（assert） | `ConditionPathExists=` 已实现（含 `!`/`|`）；其余条件与全部断言仍警告忽略、恒视为满足 | 简化 |
| unit 搜索路径 | 完整优先级表（/etc、/run、/usr、user 各层） | 系统：/etc/systemd/system、/run/systemd/system、/usr/lib/systemd/system；用户：$XDG_CONFIG_HOME/systemd/user、/etc/systemd/user、/usr/lib/systemd/user（manager.c `default_unit_paths`）。缺 /usr/local/lib、/lib 别名层与 `$XDG_RUNTIME_DIR/systemd/user` 等 | 简化 |
| drop-in | `foo.service.d/*.conf` 与类型级 `service.d/` | 实例级已实现；类型级共享 drop-in 未实现 | 简化 |
| `.wants/.requires` 目录 | 加载时并入依赖 | 已实现（config.c `unit_load`） | — |
| 模板实例 `foo@bar.service` | 完整支持 | fragment 回退到模板已实现；`%i/%I` 中 `%I`（反转义实例）未实现，`%i` 不做反转义 | 简化 |
| mask | `/dev/null` 符号链接 | 已实现；`systemctl mask/unmask` 总线方法未实现（手工链接可用） | 简化 |
| `[Install] Alias=` | enable 时建别名链接 | 已实现（unit.c `enable_one_unit` 对 aliases 建链）；但加载时不按 alias 名查找 drop-in（`unit_file_find_dropin_paths` 的 aliases 参数传 NULL） | 简化 |
| `UpheldBy=` | upheld 安装 | 警告忽略 | 非目标 |
| `SourcePath=`（generator） | 记录来源 | 警告忽略；无 generator 执行 | 非目标 |
| 未知键/非目标键 | 未知键报错级别可配 | 一律警告一次并忽略（见 AGENTS.md），不拒绝 unit | 简化 |
| `daemon-reload` | 重新加载并保留运行状态、重算依赖 | 逐 unit 重置重读（manager.c `manager_reload`）；运行中进程保留，但依赖闭包/排序不重算事务 | 简化 |
| 状态序列化 | 完整 serialize/deserialize，可跨 reexec | `manager_save_state/restore_state` 仅持久化 CLI 展示所需状态；不支持 reexec 接管运行中服务 | 简化 |

## 6. D-Bus API（org.freedesktop.systemd1）

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| Manager 方法集 | 全集 | 已实现 COMPATIBILITY.md 所列最小集 + ReloadOrRestart/TryRestart、ResetFailed(Unit)、GetJob/CancelJob/ClearJobs、ListJobs、ListUnitsFiltered/ByNames、ListUnitFilesByPatterns、GetDefaultTarget | 简化 |
| `StartTransientUnit` | 瞬态 unit（systemd-run、dbus-broker 无 `SystemdService=` 的激活依赖） | 已实现 service 类型的完整属性子集与 aux 列表（dbus.c `method_start_transient_unit`）；socket/timer/path 名称被接受但其 `Listen`/`TimersMonotonic`/`TimersCalendar`/`Paths` 等类型专属属性未实现，返回 PropertyReadOnly；`systemd-run --on-active=` 等定时器形态不可用 | 简化 |
| `StartAuxiliaryScope/EnqueueUnitJob` | 辅助 scope / 入队 job | 未实现 | 缺失 |
| `SetUnitProperties` | 运行时改属性 | 未实现 | 缺失 |
| `KillUnit` | whom=main/control/all + cgroup | 已实现 main/control/all 与 `*-fail` 变体（`NoSuchProcess`）、空 whom=all、非法 whom/信号的 `InvalidArgs`（dbus.c `unit_method_kill`/`method_kill_unit`、manager.c `unit_kill`）；all 经进程组 + 后代遍历近似 cgroup（同上逃逸缺口）；`QueueSignalUnit`（SI_QUEUE 实时信号）未实现 | 简化 |
| `FreezeUnit/ThawUnit/CleanUnit` | 支持 | 未实现 | 非目标 |
| `RefUnit/UnrefUnit`（Manager） | 按名引用 | 未实现；Unit 对象的 `Ref`/`Unref` 与 `StartTransientUnit` 的 `AddRef` 已实现（dbus.c `bus_unit_add_ref`） | 简化 |
| `SetEnvironment/UnsetEnvironment`（Manager） | 全局环境块 | 已实现（含 `UnsetAndSetEnvironment`）；`SetActivationEnvironment(a{ss})` 作为非上游键接受并丢弃（dbus.c `method_set_activation_environment`），broker 的 `UpdateActivationEnvironment` 转发走上游 `SetEnvironment` | — |
| `Halt/PowerOff/Reboot/KExec/Exit/SwitchRoot/SoftReboot` | 系统生命周期 | 未实现；PID 1 关机语义为停止服务后退出，不调用 reboot(2)（见 AGENTS.md） | 非目标 |
| `LinkUnitFiles/MaskUnitFiles/UnmaskUnitFiles/PresetUnitFiles/ReenableUnitFiles/SetDefaultTarget` | 安装扩展 | 未实现 | 缺失 |
| `Subscribe` 信号 | 订阅后收 PropertiesChanged 等 | 已实现订阅跟踪；被总线客户端引用的 unit（`AddRef`/`Ref`）无需 Subscribe 也向 API 总线发 PropertiesChanged（dbus.c `bus_unit_send_change`，对应上游 `bus_foreach_bus`）；信号覆盖面为已实现属性 | 简化 |
| Manager 属性 | 真实值 | `Version="257 (systemd-lite)"`、`Features="-CGROUP -NAMESPACES"`、`Architecture` 硬编码 x86-64、`SystemState` 仅 running/stopping（无 degraded/starting）、`Virtualization/Tainted` 空、时间戳部分合成（dbus.c `mgr_prop_s`） | 简化 |
| accounting 属性 | cgroup 真实数据 | UINT64_MAX 哨兵；`ControlGroup` 合成标识；`GetUnitProcesses` 只报管理器跟踪的 PID，非 cgroup 枚举 | 非目标 |
| `Conditions/Asserts` 属性 | 条件明细 | 恒空数组，结果恒 true | 非目标 |
| `ExecStart` 等命令属性 | 含解析后完整 argv 与时间戳 | 已实现 `a(sasbttttuii)` 与 `...Ex a(sasasttttuii)` 结构；时间戳部分字段为 0 | 简化 |
| `*TimestampMonotonic` 属性 | CLOCK_MONOTONIC 值 | 返回与实时时间戳相同的值（dbus.c `unit_prop_timestamp`）；`systemd-run --wait` 的 runtime 显示因此不准 | 简化 |
| `UID/GID` 属性 | spawn 时解析并固定的 ref_uid/ref_gid | 读取时按 `User=`/`Group=` 查 passwd（dbus.c `unit_prop_identity_u`），未设置时 UINT32_MAX | 简化 |
| 瞬态 unit GC | 上游 `unit_may_gc`/`unit_gc_sweep`：inactive（或 CollectMode=inactive-or-failed 时 failed）且无引用即回收 | 无 `CollectMode=inactive-or-failed` 且从未被客户端引用过的瞬态 unit 停止后保留，以便 `systemctl stop/start/restart` 继续可用；`CollectMode=inactive-or-failed` 或引用归零后回收（manager.c `unit_may_gc`） | 简化 |
| 错误名 | 全集 | 未实现方法统一 UnknownMethod；已实现路径使用文档错误名（NoSuchUnit/UnitMasked/BadUnitSetting/UnitExists/PropertyReadOnly/JobTypeNotApplicable/OnlyByDependency 等，dbus.c `unit_validate_load_state`） | 简化 |
| 直连 driver | 完整 org.freedesktop.DBus | Hello/AddMatch/RequestName/ListNames/GetId/BecomeMonitor 子集（COMPATIBILITY.md） | 简化 |
| polkit 授权 | 非特权客户端经 polkit | 无 polkit；私有连接通过 SO_PEERCRED 限定管理器 UID 或 root；公共总线的服务控制、作业和环境修改方法由 sd-bus 校验发送者权限，unit 文件管理另校验 UID | 非目标 |

## 7. 自带 CLI 与客户端兼容

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| 兼容方式 | — | 真实 systemctl/busctl 走 D-Bus 全兼容路径；自带 CLI（`systemd-lite VERB`）仅 show/status/list-units/list-unit-files/daemon-reload/start/stop/restart/reload/try-restart（main.c `run_cli`） | 简化 |
| `systemctl isolate/default/rescue/emergency` | 目标切换 | 未实现 | 缺失 |
| `systemctl cat/edit/link/revert/preset/mask/unmask` | 文件管理 | 未实现（enable/disable 走总线已实现） | 缺失 |
| `systemctl kill/clean/freeze/thaw` | 进程控制 | kill 部分（见 §6），其余未实现 | 缺失 |
| `systemctl set-environment/show-environment/unset-environment` | 环境块 | 已实现（走 Manager `SetEnvironment`/`UnsetEnvironment`） | — |
| `systemd-run` | 瞬态服务/定时器 | 服务形态可用：`--unit`、`-p`、`--setenv`、`--working-directory`、`--wait`（退出码传播）、`--pipe`（stdio fd 转发）、`--collect`；`--on-active=` 等定时器/scope 形态与 `--pty` 不可用（类型专属瞬态属性未实现） | 简化 |
| `systemd-analyze` | 启动分析 | 无对应数据（StartupFinished 时间戳合成） | 非目标 |
| `journalctl` 集成 | 日志归集 | 无 journald；子进程 stdio 继承管理器 | 非目标 |
| `hostnamectl/timedatectl/loginctl` | 主机管理 | 非目标 | 非目标 |

## 8. 运行时与容器行为

| 项 | 标准 systemd | systemd-lite | 类别 |
| --- | --- | --- | --- |
| PID 1 职责 | 完整 init（挂载、sysctl、udev、信号转发等） | 孤儿回收 + 服务监督 + SIGTERM/SIGINT 优雅关机（停服务后退出）；不做挂载/sysctl/设备管理 | 非目标 |
| cgroup 进程归属 | 每 unit 独立 cgroup | 无 cgroup；子进程留在管理器 cgroup，`NotifyAccess` 用 PID 启发式 | 非目标 |
| machine-id | 首次启动生成 | 系统 scope 初始化空 `/etc/machine-id`（dbus-broker 需要）；不生成随机 ID | 简化 |
| journal socket | journald 绑定 | 无 journald 时绑定丢弃日志的排水 socket（dbus-broker-launch 需要该路径存在） | 简化 |
| 用户会话 | logind/PAM 自动建立 | 无 logind/PAM；需显式以该用户启动并导出 `XDG_RUNTIME_DIR`（COMPATIBILITY.md 端点节） | 非目标 |
| 非 root 默认 scope | systemctl 默认用户 scope | 管理器同样默认用户 scope；`--test-mode/--unit-path/SYSTEMD_LITE_RUNTIME` 保持系统 scope（main.c） | 简化 |
| `XDG_RUNTIME_DIR` 推导 | logind 提供 | 未设置时按 `/run/user/<uid>` → `$HOME/.local/state/systemd-lite/runtime` 推导；原生 systemctl/busctl 不做此推导 | 简化 |
| 看门狗（硬件/运行时） | RuntimeWatchdogSec 等 | 非目标 | 非目标 |
| 链接方式 | 动态链接 libsystemd-shared | 全静态、无 dlopen（每次实现变更后验证，tests/static-check.sh） | 设计约束 |

## 维护约定

- 新发现的差异先在本文件登记（含代码位置与验证依据），再决定是否对齐。
- 对齐某项后从本表移除，在 COMPATIBILITY.md 增补契约，并在 tests/
  增加真实 systemctl/busctl 黑盒断言（见 AGENTS.md）。
- 非目标项不属于缺陷；如需纳入范围，按独立任务处理。
