# Dockerfile 示例

每个示例都从仓库根目录构建（先 `meson compile -C build` 产出静态二进制，
再 `docker build -f examples/<name>.Dockerfile -t <tag> .`）。所有示例均在
真实容器里验证过：系统总线、`systemctl`/`busctl`、enable/disable 可用。

| 文件 | 基础镜像 | 形态 |
| --- | --- | --- |
| `alma9.Dockerfile` | almalinux:9 | root PID 1，系统 scope |
| `alma9-user.Dockerfile` | almalinux:9 | `USER alice`，自动用户 scope |
| `rocky9.Dockerfile` | rockylinux:9 | root PID 1（需安装 systemd/dbus-broker） |
| `debian12.Dockerfile` | debian:12 | root PID 1（需安装 systemd/dbus/dbus-broker） |
| `debian12-user.Dockerfile` | debian:12 | `USER alice`（另需 dbus-user-session） |

## root 形态

```sh
docker build -f examples/alma9.Dockerfile -t sl-alma9 .
docker run -d --name sl-alma9 sl-alma9
docker exec sl-alma9 systemctl status
docker exec sl-alma9 busctl list
```

Alma/Rocky 系镜像自带 dbus-broker 的 socket 激活 unit；Debian 需要
`apt-get install systemd dbus dbus-broker`（安装后 `dbus.service` 自动指向
dbus-broker）。Rocky 最小镜像不带 systemd 客户端，需
`dnf install systemd dbus-broker`。machine-id 为空时管理器会在启动时初始化。

## USER（非 root）形态

```sh
docker build -f examples/alma9-user.Dockerfile -t sl-alma9-user .
docker run -d --name sl-alma9-user --tmpfs /run:mode=1777 \
    --tmpfs /run/user:mode=1777 --tmpfs /run/systemd:mode=1777 sl-alma9-user
docker exec -u alice -e XDG_RUNTIME_DIR=/run/user/1000 sl-alma9-user \
    systemctl --user status
```

要点：

- 非 root 启动自动进入用户 scope，无需 `--user`。
- 原生 `systemctl --user`/`busctl --user` 客户端要求导出
  `XDG_RUNTIME_DIR=/run/user/<uid>`，且该目录可创建。`/run`、`/run/user`、
  `/run/systemd` 在基础镜像里属 root，所以需要三个 tmpfs（或等价的可写
  挂载）；`/run/systemd` 可写是为了 broker 的日志 socket
  `/run/systemd/journal/socket`。
- dbus-broker 要求非空 `/etc/machine-id`：示例在构建时写入固定值，生产
  环境建议每容器一个随机 ID（构建参数或运行时挂载）。
- Debian 的用户总线 socket unit 在 `dbus-user-session` 包里，且其 user
  preset 不启用 `dbus.socket`，示例手动补了 `sockets.target.wants` 链接。
- 不挂 tmpfs 也能跑：管理器回退到 `$HOME/.local/state/systemd-lite/runtime`
  并用自带 CLI 管理服务（`docker exec <c> systemd-lite show ...`），只是
  没有用户总线。

## 关机语义

`docker stop` 发送 SIGTERM，管理器停掉受管服务后退出；绝不调用
`reboot(2)`。
