systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

## 0.5.0 更新

- 服务启动前确认管理器已注册进程监听。启动准备失败时，可从 `ExecMainStatus` 区分工作目录、用户、用户组、标准输入输出和执行错误。
- 修复通知延期被执行握手覆盖的问题。支持通过 `EXTEND_TIMEOUT_USEC` 延长有限的 `RuntimeMaxSec=`，管理器恢复后保留延期。
- 修改心跳周期后重新计时。恢复成功退出且设置 `RemainAfterExit=yes` 的 simple 和 exec 服务，避免重复执行。
- 快照写入失败时记录警告并重试。故障期间 `SystemState` 显示 degraded，服务继续运行。
- 修复系统总线重连后 RefUnit 失败的问题。加入从 0.3.0、0.4.0 升级的容器测试。

**升级注意**　依赖退出码的脚本和 `RestartPreventExitStatus=` 等设置需检查原先统一按 203 处理的启动错误。例如工作目录错误现在返回 200，用户切换失败返回 217。

## 早期版本升级提示

从 0.3.0 或更早版本升级时，请检查已有服务的 `WatchdogSec=` 和资源限制。以前忽略的设置现在会生效，未按时发送心跳的服务可能被终止。

从 0.2.0 或更早版本升级时，`%u`、`%U`、`%g`、`%G`、`%h` 和 `%s` 按管理器身份展开。系统管理器使用 root 的信息，即使服务指定了其他 `User=`。依赖服务用户主目录或 UID 的配置请改用明确的路径或值。

从 0.1.0 升级时，系统服务还会默认继承容器环境，包括密码和令牌。可用 `--strict-environment` 恢复原行为。

## 下载与验证

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
