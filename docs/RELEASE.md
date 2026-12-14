systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

## 0.3.0 更新

- 模板单元的 `User=%i` 和 `Group=%i` 现在按实例展开。更多配置项使用 systemd v257 的说明符解析器。
- 支持逻辑 slice、隐式父级、服务与 socket 归属及停止传播。不会创建 cgroup 或实施资源限制。
- 修复管理器内部日志接收器占用 journald 监听路径的问题，增加容器重启后用真实 journald 和 logger 验证日志写入的测试。
- 支持 socket 的 `Symlinks=`，可由 journald 的 dev-log 单元创建 `/dev/log`。停止时按 `RemoveOnStop=` 处理链接。

**升级注意**　`%u`、`%U`、`%g`、`%G`、`%h` 和 `%s` 按管理器身份展开。系统管理器使用 root 的信息，即使服务指定了其他 `User=`。依赖服务用户主目录或 UID 的配置请改用明确的路径或值。

从 0.1.0 升级时，系统服务还会默认继承容器环境，包括密码和令牌。可用 `--strict-environment` 恢复原行为。

## 下载与验证

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
