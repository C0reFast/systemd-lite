systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

## 0.4.0 更新

- 管理器重启后保留 `OnUnitActiveSec=` 的计时基准，恢复已接管服务的运行目录清理记录。自动重试时遵循 `RuntimeDirectoryPreserve=`。
- 服务和瞬态服务支持 `UMask=`、`Nice=`、`SupplementaryGroups=` 及文件描述符、进程数和 core 文件大小限制。
- 支持 `WatchdogSec=` 心跳监督、`RuntimeMaxSec=` 运行时限、`JobTimeoutSec=` 作业超时和重启退避。
- 合并同一条通知中的状态写入，减少心跳引起的磁盘写入。改进大批量服务启停和外部进程跟踪。

**升级注意**　从 0.3.0 升级前，请检查已有服务中上述设置，尤其是 `WatchdogSec=` 和资源限制。以前忽略的设置现在会生效，未按时发送心跳的服务可能被终止。

从 0.2.0 或更早版本升级时，`%u`、`%U`、`%g`、`%G`、`%h` 和 `%s` 按管理器身份展开。系统管理器使用 root 的信息，即使服务指定了其他 `User=`。依赖服务用户主目录或 UID 的配置请改用明确的路径或值。

从 0.1.0 升级时，系统服务还会默认继承容器环境，包括密码和令牌。可用 `--strict-environment` 恢复原行为。

## 下载与验证

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
