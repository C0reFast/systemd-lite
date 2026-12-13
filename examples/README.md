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

## Debian 13 单容器七服务

在仓库根目录构建 [services.Dockerfile](services.Dockerfile)。镜像使用本机
编译的静态二进制，构建时需要访问 Debian 软件源。

```sh
ninja -C build
docker build -f examples/services.Dockerfile -t localhost/systemd-lite:services .
docker run -d --name sl-services -p 127.0.0.1:8080:80 -p 127.0.0.1:8081:8080 localhost/systemd-lite:services
docker ps --filter name=sl-services
```

systemd-lite 作为 PID 1 加载 [multi-user.target](services/multi-user.target)，
通过 dbus.socket 激活 dbus-broker，同时管理 nginx、Apache、Redis、
PostgreSQL 17、MariaDB 和 cron。镜像只加载 `/etc/systemd-lite/units`
中的 unit。Apache 使用额外的 PIDFile 配置，容器内监听 8080。

等 Docker 显示 `healthy` 后，可以访问两个 HTTP 服务、检查数据库并重启 Redis。

```sh
curl -I http://127.0.0.1:8080/  # nginx
curl -I http://127.0.0.1:8081/  # Apache
docker exec sl-services systemctl list-units --type=service
docker exec sl-services runuser -u postgres -- psql -Atc 'select 1'
docker exec sl-services mariadb -Nse 'select 1'
docker exec sl-services systemctl restart redis-server
docker exec sl-services redis-cli ping
docker exec sl-services /usr/local/bin/check-services
docker stop -t 30 sl-services
docker rm sl-services
```

该示例用于本地演示。数据库在构建时初始化，数据保存在容器可写层，
删除容器会丢失更改。示例命令仅将两个 HTTP 端口映射到本机回环地址。

运行 `bash tests/real-services/example.sh` 可在断网的临时容器中检查
两次启动、服务健康、重载、重启及正常停机。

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
