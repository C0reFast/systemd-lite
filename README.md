# systemd-lite

一个静态链接的 C11 服务管理器，面向无特权、无 cgroup 的富容器（fat
container）。它提供未经修改的 `systemctl` 和 `systemctl --user` 所需的
systemd 进程管理子集；它不是完整的 systemd 替代品。

仓库规则见 `AGENTS.md`，协议与验收契约见 `docs/COMPATIBILITY.md`，
与标准 systemd 的逐项行为差异见 `docs/GAPS.md`。
历史提交与本轮修复见 [变更记录](CHANGELOG.md)。
各发行版（Alma、Rocky、Debian）的 Dockerfile 示例见 `examples/`。

## 下载发行版

[GitHub Releases](https://github.com/C0reFast/systemd-lite/releases) 提供 Linux amd64 和 arm64
的静态程序、Debian 13 基础镜像归档和 SHA256SUMS。下面以 arm64 为例，先下载对应文件与校验清单。

```sh
sha256sum --ignore-missing -c SHA256SUMS
tar -xzf systemd-lite-v0.5.2-linux-arm64.tar.gz
./systemd-lite-v0.5.2-linux-arm64/systemd-lite --version
docker load -i systemd-lite-v0.5.2-linux-arm64-debian13.docker.tar.gz
```

加载后的镜像名为 `systemd-lite:v0.5.2-debian13-arm64`。如需在同一容器运行七项应用，
可将解压出的程序放到源码树的 `build/src/systemd-lite`，再按 [示例说明](examples/README.md) 构建。

## 构建

```sh
meson setup build
meson compile -C build
meson test -C build
```

产物 `build/src/systemd-lite` 没有任何动态 ELF 依赖
（`tests/static-check.sh`）。协议库以源码形式 vendored 自
`vendor/REVISION` 记录的固定 systemd 版本，构建过程不会下载或替换它们。
vendored 的 `capability-util.c` 所需的 libcap 库核心以源码形式放在
`vendor/libcap` 下（来源说明见其 README.md）并静态构建，因为 RHEL 不提供
`libcap.a`。

构建依赖：meson >= 0.61、ninja、gcc/clang（C11）、gperf、python3、
awk、bash，以及 libc 的静态库。头文件全部来自 vendored 源码与系统
libc/kernel 头，不需要 libcap-devel。各发行版安装示例：

```sh
# AlmaLinux 9/10、Rocky Linux 9/10（构建工具和静态 libc 需要 CRB）
dnf install gcc gawk gperf python3 binutils
dnf install --enablerepo=crb meson ninja-build glibc-static

# Debian 13
apt-get install gcc meson ninja-build gperf python3 gawk binutils libc6-dev
```

重点支持 AlmaLinux 9/10、Rocky Linux 9/10 和 Debian 13。全量验收需要
Docker 或 rootless Podman，并从各发行版的示例运行时阶段构建测试镜像。
首次构建需要访问基础镜像仓库和发行版软件源。

## 运行

```sh
# 作为容器 PID 1（entrypoint）：启动 default.target / multi-user.target
/usr/lib/systemd-lite

# 用户 scope，同一个二进制
XDG_RUNTIME_DIR=/run/user/$UID /usr/lib/systemd-lite --user

# 非特权冒烟运行（非 PID 1）
systemd-lite --test-mode --unit-path=/path/to/units
```

`systemctl`、`systemctl --user` 和 `busctl` 通过 `/run/systemd/private`
（或 `$XDG_RUNTIME_DIR/systemd/private`）与管理器通信；当容器里存在
dbus-broker 总线时，管理器还会在其上持有 `org.freedesktop.systemd1`。

### 容器 PID 1

请使用 exec 形式的 entrypoint，让管理器直接成为 PID 1 并直接收到
`docker stop` 发来的 SIGTERM：

```dockerfile
FROM almalinux:9
COPY systemd-lite /usr/bin/systemd-lite
ENTRYPOINT ["/usr/bin/systemd-lite"]
```

启动时管理器会初始化空的 `/etc/machine-id`（没有 machine ID 时
dbus-broker 拒绝启动），以真正的 socket 激活方式启动发行版自带的
`dbus.socket` / `dbus.service`，并支持
`systemctl enable`/`disable`（`EnableUnitFiles`/`DisableUnitFiles`）。

### 容器里的用户 scope

容器里没有 PAM/logind，不会自动创建用户会话；在用户管理器运行、且每个
客户端 shell 都设置了 `XDG_RUNTIME_DIR` 之前，`systemctl --user` 会持续报
"Failed to connect to bus"。以 root 执行：

```sh
useradd -m alice
uid=$(id -u alice)
install -d -m 0700 -o alice -g alice "/run/user/$uid"
runuser -u alice -- env XDG_RUNTIME_DIR="/run/user/$uid" \
    /usr/bin/systemd-lite --user &
```

然后以该用户身份（例如 `runuser -u alice -- env XDG_RUNTIME_DIR=/run/user/$uid bash`）：

```sh
export XDG_RUNTIME_DIR=/run/user/$(id -u)
systemctl --user status
systemctl --user enable --now myservice.service
```

用户管理器会在 `$XDG_RUNTIME_DIR/bus` 上启动专属的 dbus-broker
（`%t` 展开为 `XDG_RUNTIME_DIR`），因此 `busctl --user` 同样可用。

在没有 `runuser`/`su`/`setpriv` 的镜像上（例如 AlmaLinux 10 最小镜像），
可用任何等价机制降权，例如：

```sh
python3 -c 'import os,pwd; pw=pwd.getpwnam("alice"); os.setgroups([]); \
os.setgid(pw.pw_gid); os.setuid(pw.pw_uid); \
os.execvpe("/usr/bin/systemd-lite", ["systemd-lite","--user"], \
{"HOME":pw.pw_dir,"XDG_RUNTIME_DIR":"/run/user/%d"%pw.pw_uid,"PATH":"/usr/bin:/bin"})' &
```

### 镜像指定 USER（非 root 启动）

非 root 启动时，管理器和自带 CLI 默认进入用户 scope。使用原生客户端时，
请显式运行 `systemctl --user` 或 `busctl --user`。

```dockerfile
FROM almalinux:9
COPY systemd-lite /usr/bin/systemd-lite
RUN useradd -m alice
USER alice
ENTRYPOINT ["/usr/bin/systemd-lite"]
```

`XDG_RUNTIME_DIR` 未设置时，管理器与自带 CLI 按同一规则推导：优先
`/run/user/<uid>`（可创建且属主正确时），否则回退到
`$HOME/.local/state/systemd-lite/runtime`。因此直接运行 `systemd-lite`
后，`systemd-lite show/start/stop ...` 等自带命令即可使用，用户 unit 搜索路径
（`~/.config/systemd/user`、`/etc/systemd/user`、`/usr/lib/systemd/user`）
生效。显式 `--test-mode`/`--unit-path`/`SYSTEMD_LITE_RUNTIME` 仍保持系统
scope，供测试与嵌入场景使用。

原生 `systemctl --user` / `busctl --user` 客户端不会做上述推导，它们严格
依赖 `XDG_RUNTIME_DIR`（broker 还要求非空 `/etc/machine-id` 和可写的
`/run`）。要让这些客户端在 USER 镜像里工作，需满足：

- `/run` 为可写 tmpfs（`docker run --tmpfs /run:mode=1777`，或镜像内
  `VOLUME /run` 由运行时挂载）；
- `/etc/machine-id` 非空（构建镜像时写入，或运行时挂载）；
- 每个客户端 shell 导出 `XDG_RUNTIME_DIR=/run/user/$(id -u)`。

满足后发行版自带的用户级 `dbus.socket`/`dbus-broker.service` 会被自动
激活，`systemctl --user`、`busctl --user` 与用户级 enable/disable 全部
可用（`tests/container-user.sh` 覆盖这两种形态）。不满足时管理器仍可
运行并通过自带 CLI 管理服务，只是没有用户总线。

## 从旧版升级

系统服务默认继承管理器进程的环境。用 `docker run -e APP_PORT=8080`
启动容器后，服务可以直接读取 `APP_PORT`，无需配置 `PassEnvironment=`。
同名变量的优先级从低到高依次为容器环境、`systemctl set-environment`、
`Environment=` 和 `EnvironmentFile=`。
`UnsetEnvironment=` 在命令参数展开前删除指定变量。

**升级时请检查敏感变量。** 默认情况下，容器环境中的密码和令牌也会传给所有服务。
要恢复旧版的按需传递行为，请用 `systemd-lite --strict-environment` 启动系统管理器，
并在需要该变量的服务中通过 `[Service]` 设置 `PassEnvironment=APP_PORT`。
该选项不改变 `--user` 模式的继承行为。

显式停止或重启被依赖的服务会传播给已运行的 `Requires=` 依赖方。
如果仅需尝试拉起另一个服务，可使用 `Wants=`，按需另加 `After=`。

## 真实应用兼容性

可直接构建[单容器七服务示例镜像](examples/README.md#debian-13-单容器七服务)，由 systemd-lite 作为 PID 1 管理。

[Debian 13 应用验收](tests/m20-real-services.sh) 将下列发行版 unit 复制到
独立搜索路径。在一个容器内，由同一个 systemd-lite（`--test-mode`）管理七个
同时运行的服务。测试在重载、重启和逐个停服后复查其余服务的主进程 PID
和功能响应。nginx 监听 80，Apache 改用 8080，分别校验 HTTP 状态码和
Server 响应头。构建镜像时需要软件源，验收时禁用外部网络，使用容器内的
回环地址和 Unix socket。运行 `bash tests/real-services/run.sh` 可单独复测。

| 应用 | unit 调整 | 功能检查 |
| --- | --- | --- |
| nginx | 原样 | HTTP 200，reload 后再次请求 |
| Apache HTTP Server | [增加 PIDFile](tests/real-services/apache2-pid.conf) | HTTP 200，graceful reload 后再次请求 |
| Redis | 原样 | notify 就绪，重启前后 PING 返回 PONG |
| PostgreSQL 17 | 原样，实例为 `17-main` | 以 postgres 身份执行 SQL，reload 后复查 |
| MariaDB | 原样 | notify 就绪，本地 SQL 查询 |
| cron | 原样 | 实际执行分钟任务，检查子进程回收与停止 |
| dbus-broker | 将 `dbus.service` 指向发行版 broker 单元 | socket 激活，重启后重新注册总线名称 |

Apache 的启动器退出后，管理器无法仅凭进程组确定主进程。示例 drop-in
使用 Debian 的 PID 文件路径。表中覆盖启动、就绪和非总线服务停止，
其余发行版的应用包、长期负载和完整沙箱语义不在这组测试内。

## 服务监督与执行设置

当前源码支持服务心跳、运行时限、作业超时和重启退避。例如，以下配置将
文件描述符软限额设为 4096、硬限额设为 8192，连续失败后按 1、2、4、8 秒重试。

```ini
[Service]
ExecStart=/usr/local/bin/worker
UMask=0027
LimitNOFILE=4096:8192
Restart=on-failure
RestartSec=1s
RestartSteps=3
RestartMaxDelaySec=8s
```

仅对能持续发送 `WATCHDOG=1` 的服务设置 `WatchdogSec=`。旧版本忽略的心跳、
附加组和资源限制现在会生效，升级前请检查现有 unit。
详细行为见[服务执行、监督和恢复](docs/COMPATIBILITY.md#服务执行监督和恢复)。

## 验收测试

`meson test -C build` 默认为每项测试启动一个 AlmaLinux 10 容器，用真实的
`systemctl`/`busctl` 运行黑盒测试，静态链接检查也在容器中执行。
容器运行时或镜像缺失时，测试直接报错。可通过 `SL_TEST_IMAGE` 选择测试镜像。

- `m1-cli`、`m1-service`、`m1-daemon`：unit 解析/drop-in、服务状态机
  （simple/exec/forking/notify/oneshot、钩子、重启、超时、环境变量、
  工作目录、`ExecReload` 与 `RELOADING=1`/`READY=1` 自 reload）、
  依赖排序与 `Conflicts`、孤儿进程回收、SIGTERM 关机。
- `m1-specifiers`：`Environment=`/Exec*/`WorkingDirectory=` 的 `%`
  说明符展开、`$VAR` 字面量与命令行展开边界、`:` 前缀语义。
- `m2-dbus`：Manager/Unit API、`GetAll("")`、not-found/masked/bad-setting
  语义（`UnitMasked`/`BadUnitSetting`）、管理器环境块
  （`SetEnvironment`/`UnsetAndSetEnvironment`、`systemctl set-environment`）、
  `UnknownMethod` 回退。
- `m3-activation`：socket 激活（`LISTEN_FDS`/`LISTEN_PID`）、通过
  `systemd-notify` 的 `sd_notify`、target 事务。
- `m4-user`：`--user` scope，在 `$XDG_RUNTIME_DIR/bus` 上运行真实的
  dbus-broker；管理器生成的 `USER`/`LOGNAME`/`HOME`/`SHELL`/
  `XDG_RUNTIME_DIR` 与 `WorkingDirectory=~` 的 passwd 解析。
- `m5-timer-path`：单调/日历定时器、`Persistent=` 借助 stamp 文件补触发
  （`/var/lib/systemd/timers`，stop 时删除）、`PathExists`、
  `PathChanged`、`DirectoryNotEmpty`。
- `m6-install`：`enable`/`disable`/`is-enabled`、`[Install]` 的
  `WantedBy=`、`RequiredBy=`、`Also=`、`DefaultInstance=`，以及
  `Service.Sockets=` 直接启动时的 fd 继承。
- `m7-socket-boot`：多个 socket 绑定同一个 notify 服务的冷启动，且加载
  顺序构造为服务先于其 socket 被扫描；服务必须在启动时继承全部监听 fd。
  同时覆盖回归：`READY=1` 先于 exec 确认到达时，不得给已运行的服务重挂
  启动超时。
- `m8-usability`：`Type=dbus`/`BusName=` 就绪与超时、`ExecCondition=`
  跳过/失败边界、`ConditionPathExists=`（含取反）、`User=` 目标用户的
  `%h/%U/%G` 与身份变量、`show -p User/Group`、`StandardError=null`。
- `m9-transient`：`StartTransientUnit`（busctl 直发属性、`UnitExists`/
  `UnitMasked`/`PropertyReadOnly`/`BadUnitSetting` 边界、`ExecStartEx`
  `no-env-expand`、显式 argv[0]、瞬态 unit 的 stop/start/restart、
  `CollectMode=inactive-or-failed` 回收与 `UnitRemoved`、daemon-reload
  保留配置）；真实 `systemd-run`（`--unit`/`--wait` 退出码/`--pipe`/
  `--setenv`/`--working-directory`）；dbus-broker 的
  `UpdateActivationEnvironment` 转发与无 `SystemdService=` 服务的
  按需激活，以及 `SystemdService=` 指向缺失/masked unit 时的
  "could not be found" / "is masked" 日志语义。
- `m10-kill`：`KillMode=control-group/process/mixed/none` 对主进程、
  子进程与已 reparent 孙进程的作用域；`KillSignal=SIGUSR1`、
  `SendSIGKILL=no` + `TimeoutStopSec` 的 `Result=timeout` 且进程存活；
  `KillUnit` main/control/all 与 `*-fail`/非法参数的 `NoSuchProcess`/
  `InvalidArgs`；`systemctl kill --kill-whom= -s`；瞬态
  `KillMode=process`（StartTransientUnit）与 kill 属性导出。
- `m11-restart` 覆盖单实例锁、重启后恢复监听、存活进程接管和 PID 复用检查。
- `m12-jobs-credentials` 覆盖作业替换、依赖失败、延迟启动、本地账户及数字 UID/GID。
- `m13-lifecycle` 覆盖服务就绪和清理、启动限速、触发器恢复、模板和别名、
  配置重载、状态查询与时间戳。详细行为见 [兼容性契约](docs/COMPATIBILITY.md)。
- `m14-review` 覆盖别名与安装回滚、启动及停止排序、重试和取消、触发器恢复、
  进程接管、通知和执行历史。场景编号见 [Changelog](CHANGELOG.md)。
- `m15-boundaries` 覆盖残留进程、重载与停止交错、停止排序环、接管期限、
  触发器和安装状态，核对实际进程、连接及命令退出结果。
- `m16-stress` 用 8 个并发 systemctl 客户端分批启停 32 个共享前置依赖的
  模板实例，重复 3 轮。检查依赖执行次数、重载前后 PID、停止钩子、进程回收、
  作业清空和管理器空闲时的文件描述符数量。
- `m17-concurrency` 每批用 16 个 busctl 客户端向同一服务提交相同请求，
  检查启动、重载、停止作业合并及停止期间重新启动。重载钩子阻塞期间同时读取
  主进程属性并执行 `daemon-reload`，核对作业路径、进程身份和钩子顺序。

- `m18-semantics` 覆盖健康状态、退出码、服务环境、重载通知、依赖传播、
  作业模式和冲突事务。
- `m19-features` 覆盖安装操作、运行目录、文件输出、FIFO、连接实例和
  `systemd-run` 定时任务。
- `m20-real-services` 在单个 Debian 13 容器内测试七个真实服务。
  CI 在常规矩阵之后运行它，并另行构建和启动七服务 PID 1 示例。
- `m21-transactions` 验证作业替换失败时保留原作业、整组重启前检查
  依赖与冲突、等待启动或自动重试期间的停止传播。

- `m22-adoption`、`m23-notify`、`m24-restore` 覆盖 PIDFile 归属校验、主进程
  交接、通知延期、重载信号和管理器状态恢复。
- `m25-conditions`、`m26-directories`、`m27-hooks` 覆盖文件条件和断言、
  目录生命周期、成功和失败处理器以及不再需要时自动停止。
- `m28-transient`、`m29-management`、`m30-limits` 覆盖瞬态 path 和 socket、
  单元管理、连接限制及定时器固定延迟。范围见[兼容性契约](docs/COMPATIBILITY.md)。
- `m32-reliability`、`m36-config`、`m39-trigger` 检查隔离、关机、限额恢复、目录保留、模板安装和触发限流。
- `bash tests/real-services/rpm.sh` 在 AlmaLinux 9 和 Rocky Linux 9 中分别验证 Nginx、Apache 和 D-Bus 共存。
- `m47-recovery` 至 `m51-index` 验证恢复、通知写入次数、进程属性、监督和索引回收。
- `m52-reference` 在 Debian 13 对比发行版 systemd 的配置解析结果。
- `m53-upgrade` 验证快照兼容性，可传入旧版本程序进行跨版本接管测试。
- `m54-fds` 验证管理器在较低的文件描述符软限额下能够批量启动服务，并保持服务原有限额。
- `m55-pressure` 至 `m61-diagnostics` 覆盖文件描述符耗尽、通知延期、心跳重载、服务恢复、快照重试及启动诊断。总线引用重连在 `container-bus.sh` 中验证。
- `m71-lifecycle` 覆盖重载中断、停止信号、钩子进程清理与失败重试恢复。
- `m63-assert` 至 `m69-resources` 覆盖断言依赖、离线退出、停止期限、主动重载、定时器恢复、路径监听及控制进程清理。
- CI 用 v0.3.0、v0.4.0 和 v0.5.0 实际生成的快照验证升级。详细行为见[兼容性契约](docs/COMPATIBILITY.md)。
- `m42-batch` 单独运行。8 个客户端默认启动 256 个实例，强制终止其中 16 个，验证自动恢复、重载和停止，打印启停、重载、查询耗时和常驻内存。设置 `SL_BATCH_WORKERS` 可选择 128、256、512 或 1024，容器需允许相应的进程数。
- `m31-soak` 单独运行。每轮启动 200 个实例，随机终止一个并检查恢复，
  重新加载配置后停止全部实例。检查子进程、作业、文件描述符及常驻内存。
  默认 100 轮，CI 跑 30 轮。相对首轮的常驻内存增量超过 16 MiB 或描述符增量超过 2 时失败。

容器只读挂载测试脚本和待测二进制。测试使用各自容器里的 `/run`、
D-Bus 和服务目录，直接运行内部测试脚本会被拒绝。

容器验收默认遍历五个发行版镜像。可显式传入基础镜像缩小范围，
也可通过 `SL_CONTAINER_RUNTIME` 选择 Docker 或 Podman。

```sh
SL_TEST_PARALLEL=1 bash tests/container-all.sh      # 可选，各镜像并行，各镜像内串行
tests/container-all.sh                             # 五个发行版均跑完整套件和启动场景
tests/container-all.sh build/src/systemd-lite debian:13      # 指定基础镜像
bash tests/container-test.sh build/src/systemd-lite m2-dbus  # 单项测试，默认 AlmaLinux 10
image=$(bash tests/prepare-container-image.sh debian:13)
bash tests/container-test.sh build/src/systemd-lite m31-soak "$image"
# 可选，旧程序也以只读方式挂载到同一个一次性容器
SL_PREVIOUS_BINARY=/path/to/old/systemd-lite bash tests/container-test.sh build/src/systemd-lite m53-upgrade "$image"
# 可选长测，完成最少轮数后每轮间隔 30 秒，持续到指定秒数
SL_SOAK_SECONDS=86400 SL_SOAK_ROUNDS=100 bash tests/container-test.sh build/src/systemd-lite m31-soak "$image"
meson test -C build --repeat 20 -j2 --print-errorlogs m16-stress m17-concurrency
image=$(bash tests/prepare-container-image.sh rockylinux:10) &&
    SL_TEST_IMAGE="$image" meson test -C build
tests/matrix-container.sh build/src/systemd-lite   # 五个发行版的 systemctl/busctl
tests/pid1-container.sh   build/src/systemd-lite   # 真实 PID 1 冷启动 + 关机
tests/container-bus.sh    build/src/systemd-lite   # machine-id、dbus-broker 激活、
                                                   # enable/disable、非特权用户管理器 + 用户总线
tests/container-user.sh   build/src/systemd-lite   # USER 镜像：非 root 自动用户 scope、
                                                   # 运行时目录回退，以及可写 /run 下的用户总线
```

## 许可证

项目自身代码采用 LGPL-2.1-or-later，许可正文见 [LICENSE](LICENSE)。
随仓库分发的第三方组件及各自许可见 [vendor/README.md](vendor/README.md)。
