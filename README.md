# systemd-lite

一个静态链接的 C11 服务管理器，面向无特权、无 cgroup 的富容器（fat
container）。它提供未经修改的 `systemctl` 和 `systemctl --user` 所需的
systemd 进程管理子集；它不是完整的 systemd 替代品。

仓库规则见 `AGENTS.md`，协议与验收契约见 `docs/COMPATIBILITY.md`，
与标准 systemd 的逐项行为差异见 `docs/GAPS.md`。
各发行版（Alma、Rocky、Debian）的 Dockerfile 示例见 `examples/`。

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
# AlmaLinux 9 / Rocky 9 / RHEL 9（meson、ninja、glibc-static 在 CRB 仓库）
dnf install gcc gawk gperf python3 binutils
dnf install --enablerepo=crb meson ninja-build glibc-static

# Debian 12 / Ubuntu 22.04+
apt-get install gcc meson ninja-build gperf python3 gawk binutils libc6-dev
```

黑盒测试（`meson test`）另需发行版的 `systemd`（systemctl/busctl 客户端）
与 `dbus-broker`；Debian/Ubuntu 的用户 scope 测试还需 `dbus-user-session`。
测试用 `unshare` 建非特权命名空间，在 Docker 中运行需
`--security-opt seccomp=unconfined --security-opt systempaths=unconfined`
（或 `--privileged`）。发布验证覆盖 AlmaLinux 9（gcc 11 / glibc 2.34 /
meson 0.63）、Debian 12（gcc 12 / glibc 2.36 / meson 1.0）、Ubuntu 22.04
（gcc 11 / glibc 2.35 / meson 0.61）与 AlmaLinux 10 / RHEL 10
（systemd 257 客户端），全部测试套件通过。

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

非 root 启动时管理器自动进入用户 scope（与 `systemctl` 对非特权用户的
默认行为一致），无需 `--user` 参数：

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

## 验收测试

`meson test -C build` 在非特权的 user+PID 命名空间里，用真实的
`systemctl`/`busctl` 运行黑盒测试套件：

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

受限测试环境的环境变量开关：`SL_NO_NS=1` 跳过 user/PID 命名空间包装
（改为在容器内运行）；`SYSTEMD_LITE_RUNTIME` 重定位系统模式运行时根目录
（默认 `/run`）；`SYSTEMD_LITE_DATA` 重定位持久化定时器 stamp（默认
`/var/lib`）。

容器验收（docker 优先，无 docker 时用 rootless podman；镜像需事先拉取，
运行时选择见 `tests/container-lib.sh`，可用 `SL_CONTAINER_RUNTIME` 覆盖）：

```sh
tests/container-all.sh                             # 全量：两发行版黑盒套件 + 静态链接
                                                   # + 下列全部容器场景（推荐入口）
tests/matrix-container.sh build/src/systemd-lite   # AlmaLinux 9 (252) + 10 (257) 客户端
tests/pid1-container.sh   build/src/systemd-lite   # 真实 PID 1 冷启动 + 关机
tests/container-bus.sh    build/src/systemd-lite   # machine-id、dbus-broker 激活、
                                                   # enable/disable、非特权用户管理器 + 用户总线
tests/container-user.sh   build/src/systemd-lite   # USER 镜像：非 root 自动用户 scope、
                                                   # 运行时目录回退，以及可写 /run 下的用户总线
```
