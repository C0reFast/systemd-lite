systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

## 0.5.2 更新

- 停止服务时，若重载命令忽略终止信号，超时后仍执行 `ExecStop=` 并按配置终止主进程。设置 `SendSIGKILL=no` 时允许拒绝退出的重载命令存活。
- 快照记录停止请求。管理器恢复后，启动失败清理仍遵循 `Restart=`，显式停止不会触发自动重启。
- `Type=notify-reload` 服务在完成重载通知前退出时，重载作业失败并报告 `ReloadResult=protocol`。
- 默认清理生命周期钩子退出后遗留在其独立进程组中的后台进程。

**升级注意**　旧快照无法区分显式停止和失败清理。首次升级时，已处于停止阶段的服务沿用旧行为，不自动重启。

## 早期版本升级提示

从 0.5.0 或更早版本升级时，旧快照缺少逐条定时规则和容器启动基准。已耗尽的一次性规则保持已消费，尚未触发的 `OnBootSec=` 首次升级时可能重新计时。

从 0.4.0 或更早版本升级时，请检查依赖退出码的脚本和 `RestartPreventExitStatus=` 等设置。启动错误不再统一返回 203，例如工作目录错误返回 200，用户切换失败返回 217。

从 0.3.0 或更早版本升级时，请检查已有服务的 `WatchdogSec=` 和资源限制。以前忽略的设置现在会生效，未按时发送心跳的服务可能被终止。

从 0.2.0 或更早版本升级时，`%u`、`%U`、`%g`、`%G`、`%h` 和 `%s` 按管理器身份展开。系统管理器使用 root 的信息，即使服务指定了其他 `User=`。依赖服务用户主目录或 UID 的配置请改用明确的路径或值。

从 0.1.0 升级时，系统服务还会默认继承容器环境，包括密码和令牌。可用 `--strict-environment` 恢复原行为。

## 下载与验证

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
