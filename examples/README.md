# Dockerfile 示例

先在仓库根目录运行 `meson compile -C build`。以下示例通过
`--target system` 构建系统模式镜像，通过 `--target user` 构建
`USER alice` 的非 root 镜像。全量容器验收从同一套 Dockerfile 的
`runtime` 阶段派生测试镜像。

| 发行版 | `BASE_IMAGE` | Dockerfile |
| --- | --- | --- |
| AlmaLinux 9 | `almalinux:9` | `examples/rpm.Dockerfile` |
| AlmaLinux 10 | `almalinux:10` | `examples/rpm.Dockerfile` |
| Rocky Linux 9 | `rockylinux:9` | `examples/rpm.Dockerfile` |
| Rocky Linux 10 | `rockylinux:10` | `examples/rpm.Dockerfile` |
| Debian 13 | `debian:13` | `examples/debian13.Dockerfile` |

## root 形态

```sh
docker build -f examples/rpm.Dockerfile --build-arg BASE_IMAGE=almalinux:9 \
    --target system -t sl-alma9 .
docker run -d --name sl-alma9 sl-alma9
docker exec sl-alma9 systemctl status
docker exec sl-alma9 busctl list
```

示例安装 systemd 的客户端和 dbus-broker。Debian 13 额外安装
`dbus-user-session`，并启用用户总线的 socket unit。

## USER（非 root）形态

```sh
docker build -f examples/rpm.Dockerfile --build-arg BASE_IMAGE=almalinux:9 \
    --target user -t sl-alma9-user .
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
- dbus-broker 要求非空 `/etc/machine-id`：USER 镜像在构建时初始化它。
  运行时也可以挂载该容器自己的 machine-id。
- Debian 的用户总线 socket unit 在 `dbus-user-session` 包里，且其 user
  preset 不启用 `dbus.socket`，示例手动补了 `sockets.target.wants` 链接。
- 不挂 tmpfs 也能跑：管理器回退到 `$HOME/.local/state/systemd-lite/runtime`
  并用自带 CLI 管理服务（`docker exec <c> systemd-lite show ...`），只是
  没有用户总线。

## 关机语义

`docker stop` 发送 SIGTERM，管理器停掉受管服务后退出；绝不调用
`reboot(2)`。
