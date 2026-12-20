# 兼容性契约

接口的权威描述是 `vendor/systemd/man/org.freedesktop.systemd1.xml`，以
`vendor/systemd/src/libsystemd/sd-bus` 中的实现和固定版本的 systemd
客户端代码为依据。

## 作业与服务行为

- 启动默认目标期间 `SystemState=starting`，首批作业结束后为 `running`。
  存在失败单元、快照写入故障或服务监督定时器注册故障时为 `degraded`，关机期间为 `stopping`。
- `Requisite=` 检查活动状态，不主动启动依赖。`Requires=`、`Requisite=`
  和 `BindsTo=` 将显式停止传播到排队、启动中、等待自动重试和运行中的成员。
  重启上游会重新拉起原先 active 的成员。`BindsTo=` 还跟随意外失活。
  服务进入 failed 后，`OnFailure=` 指定的单元会收到启动请求。
- `fail` 拒绝覆盖不同的排队作业，`replace-irreversibly` 保护已有作业。
  `ignore-requirements` 跳过需求依赖，`ignore-dependencies` 还会忽略排序。
  `isolate` 要求 `AllowIsolate=yes`，保留目标依赖与 `IgnoreOnIsolate=yes`
  单元。`triggering` 停止目标及其 socket、timer 和 path 触发器。
- 派发前检查必需单元能否加载、排序环和冲突，并提前分配隐式作业。
  一个 `Wants=` 分支缺少必需依赖时，跳过该分支，保留父目标和其他可用分支。
  D-Bus 替换已有作业前会预检新请求，失败时保留原作业 ID。
  重启前统一检查根单元和待重启成员的启动依赖、冲突和排序环。
  预检后仍会在派发时重新检查。已执行的命令和进程变化不会回滚。
- `SuccessExitStatus=` 允许附加的成功退出码或信号。
  `RestartPreventExitStatus=` 优先于 `RestartForceExitStatus=` 和一般重启策略。
  unit 文件接受数字、退出状态名和信号名，瞬态服务接受 `(aiai)`。
- `Type=notify-reload` 未配置 `ExecReload=` 时发送 `ReloadSignal=` 指定的信号（默认 SIGHUP），要求服务以
  `RELOADING=1` 和本次请求之后的 `MONOTONIC_USEC=` 确认，再以 `READY=1`
  完成重载。超时使重载失败，主服务继续运行。
- `StandardOutput=` 与 `StandardError=` 支持 `file:`、`append:`、`truncate:`
  绝对路径及 `null`。`RuntimeDirectory=` 支持多个多层相对目录，按服务身份与
  `RuntimeDirectoryMode=` 建立，注入 `RUNTIME_DIRECTORY`，停止时移除本次新建的空目录。
- `ListenFIFO=` 可激活服务。`SocketUser=` 和 `SocketGroup=` 设置文件系统端点属主。
  流式 socket 的 `Accept=yes` 为每条连接分配递增编号并启动对应模板实例。
  实例可通过 fd 3 或 `StandardInput=socket`、`StandardOutput=socket` 访问连接。
- `RandomizedDelaySec=` 对每次调度的下次到期时间增加范围内的随机延迟。

## 进程交接、恢复与运行目录

- [M22](../tests/m22-adoption.sh) 用文件描述符检查 PIDFile 并读取同一文件。
  只接受普通文件。拒绝组或其他人可写的文件和末端符号链接。候选进程不能
  早于启动器，不能已经属于其他服务。独立会话允许管理器收养的子进程。
- [M23](../tests/m23-notify.sh) 按数据报检查 NotifyAccess。MAINPID 限于本服务
  独立进程组内的存活进程。EXTEND_TIMEOUT_USEC 只延长尚未到期的有限期限，
  不缩短现有等待，不修改自动重试时间。
- [M24](../tests/m24-restore.sh) 仅恢复相同 boot ID 的快照。接管存活主进程
  还要求启动时间匹配。保留退出状态、主要单调时间戳和定时器基准，重建活动
  path 和 timer 监听。daemon-reload 为仍在排队的 start 请求重算依赖。
- [M25](../tests/m25-conditions.sh) 支持 Condition 和 Assert 前缀下的 PathExists、
  PathExistsGlob、PathIsDirectory、PathIsSymbolicLink、FileNotEmpty、FileIsExecutable。
  条件不满足则跳过，断言不满足则启动作业失败。支持 `%I` 反转义和类型级 drop-in。
- [M26](../tests/m26-directories.sh) 系统模式下 StateDirectory、CacheDirectory、
  LogsDirectory 分别以 /var/lib、/var/cache、/var/log 为根目录，提供对应的
  Mode 配置和 STATE_DIRECTORY、CACHE_DIRECTORY、LOGS_DIRECTORY 环境变量。
  停止服务保留以上三类目录。RuntimeDirectory 仅逆序删除当次新建的空目录。
- [M27](../tests/m27-hooks.sh) 支持 OnSuccess、OnFailure 及各自的 JobMode，
  包括 replace、fail、replace-irreversibly、ignore-requirements 和 ignore-dependencies。
  StopWhenUnneeded 在最后一个活跃或等待启动的使用方退出后停止服务。
- [M30](../tests/m30-limits.sh) Accept=yes 支持 MaxConnections 与
  MaxConnectionsPerSource，来源为 IP 地址或 Unix 对端 UID。socket 和 path
  的触发请求支持 TriggerLimitIntervalSec 和 TriggerLimitBurst。FixedRandomDelay
  用机器 ID 和单元名生成固定延迟。机器 ID 不可用时使用全零密钥。

## 服务执行、监督和恢复

- [M47](../tests/m47-recovery.sh) 保存进入和离开 active、inactive 的实时时钟和单调时间戳。
  `OnUnitActiveSec=` 在管理器重启后继续使用上次离开 inactive 的时间。
  运行目录按相对路径、设备号和 inode 记录，清理前重新核对身份。
  自动重试等待期间，`RuntimeDirectoryPreserve=no` 清理新建的空目录，
  `restart` 和 `yes` 保留。显式停止后只有 `yes` 保留。
- [M48](../tests/m48-notify.sh) 同一数据报中对发送方单元的快照更新合并为一次。
  未知字段和重复的 `STATUS=` 不触发写入。
- [M49](../tests/m49-execution.sh) `UMask=`、`Nice=` 和三个资源限制
  `LimitNOFILE=`、`LimitNPROC=`、`LimitCORE=` 对主命令及钩子生效。
  限额支持单值、软硬值对和 infinity。无权提高硬上限时使用继承的硬上限。
  D-Bus 的 Limit 属性返回配置的硬限额，Soft 属性返回配置的软限额。
  `SupplementaryGroups=` 支持本地组名与数字 GID，可重复追加，空赋值清空。
  只设置显式配置的附加组，不通过 NSS 或 PAM 初始化用户组。
- [M50](../tests/m50-supervision.sh) 主进程收到 `WATCHDOG_USEC` 和 `WATCHDOG_PID`。
  配置有限的 `WatchdogSec=` 后，服务进入 active 时开始计时。
  通过 NotifyAccess 检查的 `WATCHDOG=1` 刷新心跳。超时发送 `WatchdogSignal=`
  （默认 SIGABRT），结果为 watchdog，可用 `Restart=on-watchdog` 重试。
  心跳只更新内存，接管存活进程时重新给一个心跳周期。
  `RuntimeMaxSec=` 从进入 active 开始计时，超时结果为 timeout。
  `JobTimeoutSec=` 从作业安装开始计时，包含排序等待，超时结束作业，
  已启动的进程仍由服务自己的超时策略处理。
  `RestartSteps=` 和大于初始延迟的有限 `RestartMaxDelaySec=` 同时启用时，
  延迟从非零 `RestartSec=` 按等比数列增长，达到上限后保持不变。
- [M51](../tests/m51-index.sh) 单元名、主进程和控制进程 PID、作业 ID 使用索引查询。
  管理器接管外部主进程时校验启动时间并尝试监听 pidfd。内核不支持或容器禁止时回退到轮询。
- [M52](../tests/m52-reference.sh) 在 Debian 13 容器中使用独立的单元目录，
  将发行版 `systemd --system --test` 的配置解析结果与真实 `systemctl show`
  读到的 16 个属性比较。该测试只比较配置，不启动第二个 PID 1。
- [M53](../tests/m53-upgrade.sh) 快照格式为 `format=1`，允许未知字段，跳过未知版本。
  旧版没有格式标记和离开 inactive 的时间戳时，用 ExecStart 时间近似恢复触发基准。
  旧版未记录的目录不参与清理。可通过 `SL_PREVIOUS_BINARY` 指定要验证的旧版本。
- [M54](../tests/m54-fds.sh) 守护进程在继承的文件描述符软限额较低时，
  尝试将自身软限额提高到 8192 或容器硬上限中的较小值，保持硬上限不变。
  服务未指定 `LimitNOFILE=` 时仍继承原始限额。Type=exec 完成握手后释放通信描述符。
  若硬上限也很低，需在运行容器时为并发服务预留足够的描述符。

## 0.5.2 服务生命周期

[M71](../tests/m71-lifecycle.sh) 验证以下行为。

- 停止服务时，若重载命令忽略终止信号，超时后仍执行 `ExecStop=` 并按配置终止主进程。设置 `SendSIGKILL=no` 时允许拒绝退出的重载命令存活。
- 快照记录停止请求。管理器恢复后，启动失败清理仍遵循 `Restart=`，显式停止不会触发自动重启。
- `Type=notify-reload` 服务在完成重载通知前退出时，重载作业失败并报告 `ReloadResult=protocol`。
- 默认清理生命周期钩子退出后遗留在其独立进程组中的后台进程。

旧版快照缺少停止请求标记，恢复停止中的服务时按显式停止处理。

## 0.5.1 故障处理与恢复

- [M63](../tests/m63-assert.sh) 断言失败会阻止有启动顺序的 Requires 依赖方启动。条件不满足仍可跳过。
- [M64](../tests/m64-offline.sh) 同一 boot ID 内，快照中运行或重载的服务在管理器离线期间失去主进程，
  无法取得退出码。对 `Restart=always` 和 `Restart=on-failure` 按 resources 处理，
  沿用重启退避和启动限速。明确停止的服务不走这条恢复路径。
- [M65](../tests/m65-deadline.sh) 无限停止期限覆盖先前的启动期限，包括从旧版快照恢复时。
- [M66](../tests/m66-reloading.sh) 主动发送 `RELOADING=1` 后按 `TimeoutStartSec=` 等待
  `READY=1`。超时保留运行中的主进程并设置 `ReloadResult=timeout`。主动重载期间可重复启动或启动依赖方。
- [M67](../tests/m67-consumed.sh) 一次性规则按类型和时长记录是否消费，目标繁忙时也会消费。
  新增或修改的规则单独计算，显式重启 timer 会清空消费记录。
- [M68](../tests/m68-boot.sh) `OnBootSec=` 以同一运行目录和 boot ID 下首次启动管理器的时间为基准，
  `OnStartupSec=` 随管理器启动重新计时。旧版快照没有逐条记录，elapsed 状态按已耗尽处理，
  其他状态根据激活和上次触发时间估算。首次升级时尚未到期的 OnBootSec 可能重新计时。
- [M69](../tests/m69-resources.sh) 安装路径监听失败时标记单元失败，缺失的路径仍监视其祖先。
  恢复时校验控制进程的启动时间及 PID 归属，按 KillMode 和 SendSIGKILL 清理中断的命令。
  条件跳过后 ExecStopPost 失败保留 condition。快照重试由主循环检查，监督定时器注册失败时
  主循环也会检查心跳和运行期限并重试注册。
- [M70](../tests/m53-upgrade.sh) 使用 v0.3.0、v0.4.0 和 v0.5.0 的实际快照验证升级，
  包括已触发的 OnBootSec 任务不会重复执行。

## 0.5.0 故障处理与恢复

- [M55](../tests/m55-pressure.sh) 启动时，子进程等待管理器注册退出监听和必要的执行握手监听。
  注册失败时终止并回收子进程。低文件描述符硬限额下核对管理器报告的 PID 和实际子进程。
- [M56](../tests/m56-extend.sh) 启动阶段收到的 `EXTEND_TIMEOUT_USEC` 不会被执行握手覆盖。
  运行中也可延长尚未到期的有限 `RuntimeMaxSec=`，不改变心跳期限。
  同一次启动内，管理器恢复时沿用延期后的单调时钟期限。修改运行时限会清除延期。
- [M57](../tests/m57-watchdog.sh) 修改 `WatchdogSec=` 后从重载时开始按新周期监督。
  配置不变时重载不重置心跳。管理器重新接管进程时给予一个完整周期。
  运行中进程的环境变量不会随配置更新，改变心跳周期时需同步调整服务。
- [M58](../tests/m58-exited.sh) 对成功退出且设置 `RemainAfterExit=yes` 的 simple、exec 和
  oneshot 服务恢复 active/exited，重复 start 不再执行命令。
- [M59](../tests/m59-snapshot.sh) 每个单元在一段连续的快照故障中首次失败时记录警告，
  约一秒后重试保存最新状态。用 `systemctl show -p SystemState` 可查看降级状态。
  成功写入后清除该故障。重试成功前管理器崩溃仍可能丢失最近的状态。
- [M60](../tests/container-bus.sh) 系统总线断开时释放该连接的单元引用跟踪。
  连续重启总线后可重新调用 RefUnit 和 UnrefUnit，其他服务的主进程不变。
- [M61](../tests/m61-diagnostics.sh) 子进程初始化失败保留 systemd 退出码，包括 CHDIR 200、
  EXEC 203、STDIN 208、STDOUT 209、GROUP 216、USER 217 和 STDERR 222。
  可用 `systemctl show -p ExecMainStatus` 查询主进程的退出码。
- [M62](../tests/m53-upgrade.sh) CI 从 v0.3.0、v0.4.0 标签构建旧管理器，在 Debian 13
  容器中让当前管理器接管存活服务，并检查已完成任务和定时器状态。

## 0.1.0 新增行为

- [M32～M34](../tests/m32-reliability.sh) 隔离目标会取消目标之外仍在等待的启动。
  同一 boot ID 的快照保留启动限额窗口及计数。管理器收到退出信号后按启动排序的反序停止服务，
  等待停止钩子结束。遇到排序环时打破等待，继续关机。
- [M36～M38](../tests/m36-config.sh) 支持 ConditionDirectoryNotEmpty、AssertDirectoryNotEmpty，
  以及启动 ID、机器 ID、主机名和内核版本说明符 `%b %m %H %v`。
  RuntimeDirectoryPreserve=yes 保留运行目录，restart 在重启时保留。
  指定模板的 preset 支持 `enable worker@.service red blue` 形式的实例列表。
- [M39～M40](../tests/m39-trigger.sh) 瞬态 socket 接受 MaxConnections、MaxConnectionsPerSource。
  瞬态 socket 和 path 都接受 TriggerLimitIntervalUSec、TriggerLimitBurst。实际触发超过限额时
  停止监听并报告 `trigger-limit-hit`，reset-failed 清空计数。

## 范围

支持的 unit 类型为 service、target、socket、timer、path、slice。服务覆盖
simple、exec、forking、notify、notify-reload、dbus、oneshot 执行方式；有序的 start/stop 钩子；
重启策略；start/stop 超时；环境变量；工作目录。依赖覆盖 After、Before、
Requires、Requisite、BindsTo、PartOf、Wants、Conflicts、OnFailure、OnSuccess。

`Requires=` 会将依赖拉入启动事务。依赖无法加载，或依赖按排序关系
先启动且启动失败时，本 unit 的启动 job 以 `dependency` 结束。
`tests/m12-jobs-credentials.sh` 覆盖 `Requires=` 与 `After=` 同时配置时的场景。

逻辑 slice 按名称建立父子关系，允许省略单元文件，保留 mask 和 drop-in 语义。
service 和 socket 的 `Slice=` 会自动添加对父 slice 的 `Requires=` 和 `After=`。
系统实例默认使用 `system.slice`，用户实例默认使用 `-.slice`。
停止父 slice 会停止成员。D-Bus 的 `Slice`、`SliceOf`、`ControlGroup` 反映逻辑层级，
进程查询只包括管理器跟踪的主进程。管理器不创建 cgroup、不迁移进程，也不实施资源限制。

cgroup、命名空间、挂载、设备管理、网络配置、主机时钟/主机名管理、reboot
系统调用、polkit、SELinux、PAM 均不在范围内。解析到非目标设置时输出一条
警告，unit 仍保持可加载。不模拟任何资源控制器或 cgroup 进程枚举。

说明符展开使用固定版本的 systemd `specifier_printf()`。依赖和触发目标使用
unit 名称说明符集合。身份、环境变量设置、目录、文档、定时表达式、监听地址、
监视路径和 Exec* 参数等可使用完整集合中的已实现项，包含 `%i/%I/%n/%N/%p/%P/%j/%J/%f`。
`%%` 转义为 `%`。身份设置展开失败会拒绝加载，普通设置中的未知说明符会产生警告。
`Environment=` 与
`EnvironmentFile=` 中的 `$VAR` 保持字面量，`$VAR`/`${VAR}` 展开只发生在
Exec* 命令行参数上；可执行路径的 `:` 前缀禁用整条命令行的变量展开，
`@` 前缀设置独立 argv[0]。`show -p Environment` 报告展开后的赋值。

在 socket、timer 或 path 单元中，给任一监听地址、触发时间或监视路径指令
赋空值，会清空该单元此前配置的同类列表，包含其他指令名添加的条目。
后续赋值会建立新列表，drop-in 也可据此替换主文件的配置。

系统和用户 scope 默认继承管理器进程环境，方便使用容器注入的变量。
这与上游系统管理器不同。系统 scope 可用 `--strict-environment` 恢复仅传递
`PassEnvironment=` 指定的进程变量。两者都合入管理器环境块、unit 的 `Environment=`
和 `EnvironmentFile=`，同名时后者优先。未设置 PATH 时回退到
`/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin`。
`UnsetEnvironment=` 在参数展开前最后生效。

每次启动分配 `INVOCATION_ID`，同一轮调用的各阶段共用该值，D-Bus
`InvocationID` 返回对应的 16 字节。每个执行进程获得 `SYSTEMD_EXEC_PID`，
用户服务另有 `MANAGERPID`。主进程存活时的钩子可读 `MAINPID`。
`ExecStopPost=` 获得 `SERVICE_RESULT`，有主进程退出记录时还会收到
`EXIT_CODE` 和 `EXIT_STATUS`。通知和 socket 激活仍注入 `NOTIFY_SOCKET`
及 `LISTEN_FDS`、`LISTEN_PID`、`LISTEN_FDNAMES`。

服务的身份变量（`USER`/`LOGNAME`/`HOME`/`SHELL`）按实际运行用户生成。
`%u/%U/%g/%G/%h/%s` 说明符按管理器身份展开，系统实例使用 root。
`User=`、`Group=`、`SocketUser=`、`SocketGroup=` 支持实例说明符，
展开失败或身份格式无效时拒绝加载。模板中的 `User=%i` 可使用数字 UID。
数字 UID 和 GID 需在对应的本地账户文件中存在。用户 scope 另注入
`DBUS_SESSION_BUS_ADDRESS=unix:path=$XDG_RUNTIME_DIR/bus`（unit 显式
赋值优先）。

passwd/group 查询只读 `/etc/passwd` 与 `/etc/group`
（src/user-util-lite.c），不经 NSS：glibc 的 getpwnam/getpwuid（含 `_r`
变体）会按 /etc/nsswitch.conf dlopen NSS 模块，静态二进制不允许，且发行版
镜像列出的 `sss` 模块在精简环境中缺失，会令 glibc 直接 SIGFPE。LDAP/SSSD
等 NSS 后端用户因此不可解析，属已记录差距（docs/GAPS.md）。

Exec* 命令行的 `%` 说明符在整个 unit（fragment 与全部 drop-in）加载
完成后按参数展开一次，`$VAR` 在启动进程时展开。

`Type=dbus` 与 `BusName=` 已实现：服务就绪以总线名出现为准（监听
`NameOwnerChanged` 并查询当前属主），`After=` 该服务即保证名就绪；
名丢失触发停止，`TimeoutStartSec=` 内名未出现则启动超时失败。
`ExecCondition=` 按 systemd.service(5) 语义执行：退出码为 1..254 且未被 `SuccessExitStatus=` 接受时跳过
启动（unit 保持 inactive，`ConditionResult=no`，job 仍为 done），
255 或异常退出（含 exec 失败）使 unit 失败。`ConditionPathExists=`
（含 `!` 取反与 `|` 触发条件）在启动时求值，未满足则跳过；配合 path
unit 可声明式等待文件出现。`StandardError=null` 将子进程 stderr 重定向
到 /dev/null。

`WorkingDirectory=~` 解析为目标用户（配置了 `User=` 时为该用户，否则为
管理器 euid）的 passwd home，而非管理器继承环境中的 `$HOME`；`-` 前缀
对缺失（ENOENT）或不可进入（EACCES）的目录均不视为致命。
`WorkingDirectory=` 的绝对路径校验在 `%` 说明符展开之后进行（`%h`、
`%t` 等展开为绝对路径的设置可用）。

`UnsetEnvironment=` 作用于子进程最终合并环境（execve 前），因此也能
移除管理器自身继承的变量（如 `docker run -e` 传入的敏感值），与上游
exec_child 的 unset_env 语义一致。

`EnvironmentFile=` 的路径展开说明符，文件内容保持字面值。
参数展开与 `execve` 使用同一份最终环境。可执行文件查找支持以冒号分隔的
`ExecSearchPath=`。无法展开说明符的 Exec 命令按整条忽略。

### 启动、停止和触发

- `Type=notify` 在就绪前正常退出会产生 `Result=protocol`。指定了
  `PIDFile=` 的 forking 服务在启动器退出后继续等待有效 PID，沿用启动期限。
  `TimeoutSec=` 同时设置两个期限，后续 `TimeoutStartSec=` 或
  `TimeoutStopSec=` 可单独覆盖。
- `Restart=on-failure` 不改变 oneshot 成功退出后的状态。需要保持 active
  时设置 `RemainAfterExit=yes`。启动超时可触发 on-failure 和 on-abnormal。
  手动启动和自动重启都消耗启动额度，`StartLimitIntervalSec=0` 关闭限速。
  达到上限会报告 `start-limit-hit`，`reset-failed` 清除限速和重启统计。
- 启动前置命令失败、条件命令跳过启动、主进程自然退出时都会执行
  `ExecStopPost=`。停止命令未忽略的失败会中断当前阶段的命令链，
  `ExecStop=` 失败后仍进入停止后清理。钩子的退出状态与主进程分开记录。
- 主进程在 `ExecStop=` 执行期间退出时，管理器等待停止命令完成或超时，
  再清理主进程组。`ExecStop=` 超时后仍按 `KillMode=` 发送初始终止信号，
  `SendSIGKILL=no` 仅跳过最终信号。即使主进程随后退出，结果仍为 `timeout`。
- `ExecReload=` 超时后保留仍在运行的主进程，记录 `ReloadResult=timeout`。
  默认配置下，管理器同时清理重载命令独立进程组内的后台进程。
- 重启父 unit 时递归重启活跃的 `PartOf=` 成员。socket 激活遇到有序依赖
  失败后恢复监听。定时器不会为仍在运行的目标重复更新触发时间。
  `DirectoryNotEmpty=` 配合 `MakeDirectory=yes` 会创建监视目录。
- 搜索路径中同类型文件的普通别名与正名共享运行实例。指向模板文件的
  实例链接保留实例名。删除运行中服务的配置并重载后仍可停止该服务。

- 自动重试与原启动作业分别结算。失败会及时返回给调用方，重试重新拉起所需依赖。
  `Type=oneshot` 不允许 `Restart=always` 或 `on-success`，其他类型仅允许一条 ExecStart。
- `Type=forking` 不配置 PIDFile 时，只在启动器独立进程组内寻找唯一存活候选者。
  建议显式指定 PIDFile，特别是服务会创建新会话或多个工作进程时。
- 套接字启动按 ExecStartPre、绑定、ExecStartPost 的顺序进行。使用 RemoveOnStop 时，
  删除前核对路径当前指向的套接字是否仍为绑定时的节点。
- 始终按主文件和 drop-in 合并后的 User、Group 展开身份说明符。模板别名按相同实例名解析。

管理器重启后，仅在快照的 boot ID 与当前系统相同、配置仍为
`RemainAfterExit=yes` 且快照结果为 success 时恢复已完成的 active/exited 状态。
旧快照没有 boot ID，升级后首次启动可能再次执行该任务。处于停止信号阶段
的服务继续使用原有期限。重载期间停止或重启服务会中止重载命令并执行停止钩子。

`PartOf=` 决定哪些成员随同停止，`Before=` 和 `After=` 决定反向停止顺序。
包含排序环的停止请求在派发前失败。重载引入排序环时，受影响的等待作业以
`dependency` 结束，已经执行的停止钩子继续运行。定时器的 `OnUnitActiveSec=` 在目标第一次
激活之前仍等待计时基准，`RemainAfterElapse=no` 不会结束这段等待。

与标准 systemd 的逐项行为差异（含代码位置与验证依据）见
[GAPS.md](GAPS.md)。本文件只描述已实现的契约；尚未对齐的部分记录于
GAPS.md，对齐后从该清单移除并在此增补。

## Manager API

管理器以 `org.freedesktop.systemd1` 之名导出在
`/org/freedesktop/systemd1`，接口为
`org.freedesktop.systemd1.Manager`。最小方法集合：

- GetUnit、LoadUnit、RefUnit、UnrefUnit
- LinkUnitFiles、PresetUnitFiles、PresetUnitFilesWithMode、RevertUnitFiles
- SetUnitProperties（文件服务的 RestartUSec、TimeoutStartUSec、TimeoutStopUSec、RemainAfterExit）
- StartUnit、StopUnit、RestartUnit、ReloadUnit、TryRestartUnit
- KillUnit（含 Unit 对象上的 `Kill`）
- StartTransientUnit
- SetEnvironment、UnsetEnvironment、UnsetAndSetEnvironment
- ListUnits、ListUnitsByPatterns、ListUnitFiles、GetUnitFileState
- GetUnitProcesses、Subscribe、Unsubscribe、Reload
- MaskUnitFiles、UnmaskUnitFiles、ReenableUnitFiles、SetDefaultTarget
- EnableUnitFiles、DisableUnitFiles、EnableUnitFilesWithFlags、
  DisableUnitFilesWithFlags（以及 `...AndInstallInfo` 变体），
  发出 `UnitFilesChanged` 信号并 reload unit 缓存

enable/disable 在 unit 搜索路径中管理 `[Install]` 的
`WantedBy=`/`RequiredBy=`/`Also=`/`DefaultInstance=` 符号链接，支持
`--runtime`（flags 第 0 位），并拒绝 SO_PEERCRED/总线发送者 UID 既非
管理器 UID 也非 root 的调用方。

[M29](../tests/m29-management.sh) 的 set-property 使用专用
`90-systemd-lite-properties.conf` 保存修改的键。revert 只删除带有管理器标记的该文件。
preset 在各 unit 搜索路径加 `-preset` 后缀的目录中读取 .preset 文件，按首条匹配的
enable、disable 或 ignore 规则处理指定名称，未匹配时启用。

未实现的方法返回 `org.freedesktop.DBus.Error.UnknownMethod`。客户端
兼容性必须来自该协议行为，而不是检查客户端的 Version 字符串。

`LoadUnit` 只加载并返回对象路径（含 not-found 与 masked 的 stub）；
load 状态经 `LoadState`/`LoadError` 读取。`StartUnit` 等 job 方法按
`bus_unit_validate_load_state()`（src/core/dbus-unit.c）报错：
`/dev/null` mask 的 unit 为 `org.freedesktop.systemd1.UnitMasked`
（"Unit X is masked."），坏设置为 `BadUnitSetting`，不存在为
`NoSuchUnit`；对从未加载的 unit 调用 `StopUnit` 亦为 `NoSuchUnit`。
dbus-broker 据此把激活失败记为 "is masked" / "could not be found"。

管理器全局环境块（dbus-manager.c `method_set_environment` 等、manager.c
`manager_environment_modify`）由 `Environment` 属性与
`systemctl show-environment` 报告，`systemctl set-environment`/
`unset-environment` 走同一方法；此后 spawn 的服务在 unit 赋值之下、
继承环境之上合入该块（service-exec.c `unit_build_environment`）。
dbus-broker 收到 `org.freedesktop.DBus.UpdateActivationEnvironment`
后转发的 `SetEnvironment(as)` 因此生效；非上游键
`SetActivationEnvironment(a{ss})` 被接受并丢弃。

### 进程终止（KillMode=/KillUnit）

`KillMode=`（control-group/process/mixed/none）、`KillSignal=`、
`RestartKillSignal=`、`FinalKillSignal=`、`SendSIGKILL=`、`SendSIGHUP=`
与 `SameProcessGroup=` 按 systemd.kill(5) 实现（config.c、manager.c
`unit_kill_context`）。停止链对齐上游 `service_enter_signal()`：
SIGTERM 阶段无进程可等时立即升级到最终 SIGKILL；`SendSIGKILL=no`
超时后跳过 SIGKILL，unit 以 `Result=timeout` 失败，忽略初始信号的进程可能存活；
`KillMode=none` 不发任何信号、unit 直接落定。mixed 模式在主进程
退出后向其余进程补发 SIGKILL。

无 cgroup，control-group 的作用域以近似实现：spawn 时子进程
`setsid()`（`SameProcessGroup=yes` 除外），组内子孙（含已被 reparent
的孤儿）经 `kill(-pgid)` 覆盖；自行 `setsid()` 脱离组的后代经
`/proc` 父链遍历尽力查找（service-kill.c `unit_kill_group`）。既脱离组
又脱离父链的进程无法找到，此为已记录的缺口。主进程退出后进程组
id 仍被记住，`KillUnit all` 依旧能命中组内残余。

`KillUnit`/Unit `Kill`（dbus-unit.c `unit_method_kill`）：whom 为
main/control/all 及 `*-fail` 变体；空 whom 等价 all；无对应进程或
`*-fail` 无命中时为 `org.freedesktop.systemd1.NoSuchProcess`；非法
whom/信号为 `InvalidArgs`。KillUnit 不受 `KillMode=` 约束（上游
`unit_kill()` 语义）。Service 属性 `KillMode/KillSignal/
RestartKillSignal/FinalKillSignal/SendSIGKILL/SendSIGHUP/
WatchdogSignal/SameProcessGroup` 已导出；瞬态服务接受上述键（dbus-broker 发送的 `KillMode=process`
因此生效）。

### 瞬态 unit（StartTransientUnit）

签名 `ssa(sv)a(sa(sv)) → o`（dbus-transient.c `method_start_transient_unit`，
对应 src/core/dbus-manager.c）。名称须为无 fragment、无 job 的
service/socket/timer/path 名（`unit_is_pristine`），否则 `UnitExists`；
masked 名为 `UnitMasked`。属性两遍处理：先校验（`sd_bus_message_rewind`）
再应用，未知属性为 `PropertyReadOnly`（"Cannot set property X, or
unknown property."），非法值（如 `Type=bogus`）为 `InvalidArgs`；
service 缺 `ExecStart` 为 `BadUnitSetting`。aux 列表中的 unit 一并创建
并入队 start job。timer、path 和 socket 对应的辅助 service 只在触发时启动。
瞬态 path 接受 `Paths`，socket 接受 `Listen`，类型均为 `a(ss)`。

已实现的 service 属性：`Description`、依赖（`Requires/Wants/...`）、
`CollectMode`（`inactive`/`inactive-or-failed`）、`AddRef`、`Type`、
`Restart`、`RemainAfterExit`、`RestartUSec/TimeoutStartUSec/TimeoutStopUSec`、
`RestartSteps/RestartMaxDelayUSec/WatchdogUSec/RuntimeMaxUSec/JobTimeoutUSec`、
`UMask/Nice/SupplementaryGroups`、`LimitNOFILE/LimitNPROC/LimitCORE` 及其 Soft 属性、
`NotifyAccess`、`BusName`、`PIDFile`、`Exec*`/`Exec*Ex`（`a(sasb)` /
`a(sasas)`，含 `ignore-failure`、`no-env-expand`）、`User/Group`、
`WorkingDirectory`、`Environment/UnsetEnvironment/PassEnvironment/
EnvironmentFiles/ExecSearchPath`、`StandardError`（inherit/null）、
`StandardInput/Output/ErrorFileDescriptor`（`h`，dup 后接到子进程
stdio，service-exec.c `unit_spawn`）、`Sockets`。非目标设置警告一次并忽略。
瞬态属性值按上游 D-Bus 语义原样保存，不做 `%` 说明符展开。

瞬态 unit 无 fragment（`FragmentPath` 为空、`Transient=yes`、
`GetUnitFileState` 为 `transient`），不出现在 `list-unit-files`；
`daemon-reload` 保留其配置（manager.c `manager_reload`）。停止后
可用普通 `StartUnit/StopUnit/RestartUnit` 再次操作。
`CollectMode=inactive-or-failed` 的 unit 在 inactive/failed 且无 job、
无进程、无客户端引用时回收并发 `UnitRemoved`（manager.c
`manager_gc_units`）；回收后同名对象路径重新呈现 not-found stub。
其余瞬态 unit 停止后保留以便再次 start/restart，直到曾被持有的客户端
引用全部释放（与上游立即回收的差异见 GAPS.md）。瞬态 unit 不写入
`<runtime>/systemd-lite/` 状态镜像，管理器重启后不复活。

`systemd-run` 服务形态可用：`--unit`、`-p`、`--setenv`、
`--working-directory`、`--wait`（经总线监听 PropertiesChanged 并传播
退出码）、`--pipe`（stdio fd 转发）、`--collect`。定时器形态支持 `--on-active=` 和
`--on-calendar=`，使用 `TimersMonotonic` 与 `TimersCalendar`。scope 和 `--pty` 不可用。

Unit 对象的 `Ref`/`Unref` 与 `AddRef` 属性按发送者计数引用（总线客户端
用 `sd_bus_track`，直连客户端按连接生命周期，dbus.c `bus_unit_add_ref`）；
被引用的 unit 不回收，且无需 `Subscribe` 即向 API 总线发
PropertiesChanged（`bus_unit_send_change`，对应上游 `bus_foreach_bus`），
dbus-broker 的激活监视与 `systemd-run --wait` 依赖此路径。
`User`/`Group` 在 Service 接口导出，`UID`/`GID` 按配置查 passwd。

### D-Bus 激活（dbus-broker）

带 `SystemdService=` 的 `.service` 文件：broker `LoadUnit` + `StartUnit`；
不带时 broker 自行生成 `dbus-<unique>-<escaped(name)>@<n>.service` 并
`StartTransientUnit`（`ExecStart` 取自 `Exec=`，`KillMode=process`、
`CollectMode=inactive-or-failed`），管理器无需解析
`/usr/share/dbus-1/services`。dconf、gvfs、tumbler、IBus portal 等
无 `SystemdService=` 的服务因此可按需激活（tests/m9-transient.sh）。

Job 语义遵循固定版本的 `src/core/job.c` 与 `src/core/transaction.c`：
相同的待处理请求合并。restart 在 stop-start 序列中保持相同的 job ID
和 `JobType`，并在序列完成后结束。默认 replace 模式下，类型不同的请求替换可被覆盖的待处理 job，
原 job 发出结果为 `canceled` 的 `JobRemoved`。停止过程中收到的 `StartUnit`
会等待停止流程结束，再按该服务类型的启动完成条件结算。对非活跃 unit 调用 `TryRestartUnit`
会安装一个立即完成的空操作 job，已有停止作业继续执行。非 notify-reload 服务没有 `ExecReload` 时 `ReloadUnit` 以
`org.freedesktop.systemd1.JobTypeNotApplicable` 失败。

Manager 的 `Architecture` 属性使用 vendored systemd 的本机架构名称，例如
ARM64 构建返回 `arm64`，x86-64 构建返回 `x86-64`。

等待依赖的作业返回 `waiting`，已执行的返回 `running`。Manager.ClearJobs
清除等待启动和等待停止的作业。它与 Manager.CancelJob、Job.Cancel 都保留
已经开始执行的作业，包括已停止旧实例、正在等待依赖的重启作业。
由 `PartOf=` 传播的成员重启在等待停止顺序时报告 `waiting`，开始执行
停止钩子后报告 `running`。此时清空队列仍会让该成员完成重启。
取消等待启动时，有序的 Requires 依赖方不能越过已取消的启动，路径和套接字
恢复监听。等待期间到期并暂停的定时器会继续调度尚未到期的规则。
通过别名指定触发目标时，`Triggers` 和 `TriggeredBy` 按已加载实例的正名
报告关联关系。检查作业行为时应同时核对作业 ID、
JobRemoved 的结果和最终进程，避免仅凭命令返回值判断服务是否已执行。

`Type=simple` 在创建主进程后继续启动流程，`Type=exec` 则等待主程序成功执行。
两种类型都会等待已配置的 `ExecStartPost=` 完成后再报告 `done`。
主进程随后以非零状态退出时，unit 可以进入 `failed`，已发送的
`JobRemoved` 结果保持原值。`Type=oneshot` 会等待 `ExecStart=` 跑完，
因此未忽略的非零退出会让启动 job 报告 `failed`。一次性任务可用
`Type=oneshot` 让调用方等待退出结果。需要确认初始化完成的常驻服务可用
`Type=notify`，并由服务在就绪后发送 `READY=1`。

在直连连接上，管理器应答客户端使用的 `org.freedesktop.DBus` driver 小型
子集（Hello、AddMatch、RequestName、ListNames、GetId 等）。
`org.freedesktop.DBus.Monitoring.BecomeMonitor` 被接受，随后对调用方的
合成 unique name 发出 `NameLost` 信号，因此 `busctl monitor` 可以直接对
`/run/systemd/private` 工作。

Unit 对象路径为 `/org/freedesktop/systemd1/unit/<bus_label_escape(name)>`。
每个 unit 实现 Unit 接口加其类型专属接口，以及标准的
Properties.Get/GetAll/PropertiesChanged。`GetAll("")` 返回所有已实现接口
的属性。对象查找会按需加载 unit，没有 fragment 时呈现 not-found 状态。

不可用的 accounting 值使用文档规定的不可用哨兵值，通常为 UINT64_MAX。
ControlGroup 只是合成标识符。GetUnitProcesses 从管理器内部进程表返回
`a(sus)`。

### 状态查询与自带 CLI

`ListUnitsByNames` 按传入顺序返回，空数组返回零项。`GetDefaultTarget` 读取
当前配置。按绝对路径启用外部文件时，安装过程会在配置目录建立链接。

D-Bus 服务属性 `MainPID` 表示当前主进程，`ExecMainPID` 保留本轮主进程退出前的 PID。
unit 进入和离开 active、inactive 的时间按状态转换记录。带 Monotonic
后缀的属性使用单调时钟，单位为微秒。重载期间保持原有活动时间。

自带 CLI 的系统和用户控制请求走对应管理器的私有连接。系统模式显式
`--test-mode` 仍允许在隔离测试环境中执行本地事务。查询命令读取持久化快照。
快照只保存当前 PID，查询上一轮进程的 PID 和退出状态请使用 `systemctl show`。

## 端点

系统 scope：

- `/run/systemd/private`：管理器直连协议，SO_PEERCRED 限定为管理器 UID
  或 UID 0
- `/run/dbus/system_bus_socket`：由 dbus-broker 提供的外部总线；管理器
  作为客户端连接并持有 `org.freedesktop.systemd1`
- `/run/systemd/notify`：sd_notify 数据报

用户 scope：

- `$XDG_RUNTIME_DIR/systemd/private`
- `$XDG_RUNTIME_DIR/bus`
- `$XDG_RUNTIME_DIR/systemd/notify`

同一个二进制实现两种 scope。用户 scope 绝不回退到系统 unit 目录或系统
socket。

没有 logind/PAM 集成：只有以该用户身份、并将 `XDG_RUNTIME_DIR` 指向该
用户拥有的目录（0700 权限，惯例为 `/run/user/<uid>`）显式启动用户
管理器时，用户会话才存在。客户端必须导出同一个 `XDG_RUNTIME_DIR`；
unit 文件中的 `%t` 展开为该值。系统 scope 下管理器在启动时初始化空的
`/etc/machine-id`，因为没有 machine ID 时 dbus-broker 拒绝启动。

非 root 启动的管理器与自带 CLI（例如镜像使用 `USER` 指令）默认进入用户 scope。
显式 `--test-mode`、`--unit-path` 或
`SYSTEMD_LITE_RUNTIME` 保持系统 scope。`XDG_RUNTIME_DIR` 未设置时，
管理器与自带 CLI 按同一确定性规则推导（`/run/user/<uid>` 可用则用之，
否则 `$HOME/.local/state/systemd-lite/runtime`）；原生 `systemctl --user` 和
`busctl --user` 不做该推导，仍要求显式导出 `XDG_RUNTIME_DIR`。

没有 journald 时（非 root 容器，或 journald 尚未启动），管理器在
`/run/systemd/journal/socket` 绑定一个丢弃日志的排水 socket，因为
dbus-broker-launch 在该路径缺失时会退出。正式监听该路径的 socket 单元启动时，
管理器关闭自己的临时监听器，并检查路径上是否有其他活动监听器。

`PassCredentials=yes` 在 Unix socket 绑定前启用凭据传递。
`Symlinks=` 要求恰好一个文件系统监听节点，允许设置多个绝对路径并展开说明符。
已有无关文件保留，创建失败会记录警告。`RemoveOnStop=yes` 时仅删除仍指向原节点、
且设备号和 inode 未变的链接。

## 验收

黑盒测试调用真实的 systemctl 和 busctl，覆盖 status、show、show -p、
start、stop、restart、list-units、list-unit-files、daemon-reload 及其
用户 scope 等价命令。容器测试在无特权、无 cgroup 管理的环境下运行，
验证 PID 1 孤儿回收和优雅的 SIGTERM 关机。发布矩阵覆盖 AlmaLinux 9/10、
Rocky Linux 9/10 和 Debian 13 客户端。静态链接同时用 `ldd` 和 ELF 动态段检查验证。
`m10-kill` 覆盖上述 KillMode=/KillUnit 契约：四种模式对主进程、子进程
与已 reparent 孙进程的作用域、`KillSignal=`、`SendSIGKILL=no` 超时后
`Result=timeout` 且进程存活、`KillUnit` 全部 whom 变体与错误语义、
`systemctl kill`、瞬态 `KillMode=process`。

### 写操作的回归验收

| 接口或配置 | 客户端可观察的结果 | 容器用例 |
|---|---|---|
| Manager.ClearJobs | 取消等待依赖的启动作业，执行中的服务继续运行，已有失败状态保留 | m12-jobs-credentials |
| Manager.ReloadOrRestartUnit、Unit.ReloadOrRestart 及各自的 Try 变体 | 活跃服务配置 ExecReload 时执行 reload，主 PID 保持不变；无 reload 能力时执行对应的 restart 或 try-restart | m12-jobs-credentials、m2-dbus |
| Manager.StartTransientUnit | 主 unit 与所有辅助 unit 都通过校验后才调度；请求失败后名称可重用 | m9-transient |
| Manager.SetEnvironment 与 unit 环境 | execve 收到的环境中每个变量名唯一，unit 赋值覆盖 manager 同名变量 | m12-jobs-credentials |
| socket 激活 | 每个监听 FD 对应一个来源 socket unit 名；2 和 17 个端点均完整传递 | m3-activation |
| 公共总线的管理操作 | 普通用户可查询系统管理器属性，系统管理写请求受发送者权限检查；用户可管理自己的 user scope | container-bus |
| daemon-reload | 活动 socket 保留监听 FD 和等待连接，运行中命令保留启动时的 `-` 前缀语义 | m3-activation、m1-service |
| ExecReload | 重载命令失败时作业报告失败，仍在运行的服务保持 active，ReloadResult 记录原因 | m1-service |
| RefuseManualStart、RefuseManualStop | 手动请求受限，依赖可以拉起服务，管理器关机时执行 ExecStop | m1-daemon |
| DisableUnitFiles | 仅清理选定配置层里的启用链接，包括别名和 Also 指定的伴随 unit，保留发行版链接 | m6-install |
| PathChanged | 写入并关闭已有普通文件可触发服务 | m5-timer-path |
| EnvironmentFile | 缺少必需文件会阻止命令执行，带 `-` 前缀的文件可以缺失 | m1-service |
| 启动与停止 | notify 未就绪退出、延迟 PID 文件、失败清理、停止命令链、自动重启与手动限速 | m13-lifecycle |
| 模板、别名与安装 | 实例依赖展开、别名共享 PID、屏蔽模板、绝对路径启用、重载后停止 | m13-lifecycle |
| 触发器 | 有序依赖失败后恢复 socket、活跃目标不重复记时、自动创建监视目录 | m13-lifecycle |
| 复查回归 | 作业取消与合并、自动重试、安装回滚、触发器恢复、快照接管及命令历史 | m14-review |
| 生命周期边界 | 进程组清理、停止排序环、重载交错、接管期限、定时规则、模板安装及命令退出记录 | m15-boundaries |
| 查询 | 空名称列表、默认目标、主进程历史 PID、状态转换时间与命令标志 | m13-lifecycle |
| 身份与环境 | 数字 UID/GID 切换、显式组说明符、环境文件路径展开和最终参数 | m12-jobs-credentials、m13-lifecycle |
