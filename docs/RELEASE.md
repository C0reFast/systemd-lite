systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

## 0.2.0 升级提示

系统服务默认继承管理器进程的环境。通过 `docker run -e APP_PORT=8080` 注入的变量可以直接在服务中读取，也能用于 `ExecStart=` 参数展开。`Environment=` 和 `EnvironmentFile=` 可覆盖继承值，`UnsetEnvironment=` 可删除指定变量。

**多服务容器请注意：** 密码和令牌也会默认传给所有服务。要恢复 0.1.0 的行为，请以 `systemd-lite --strict-environment` 启动系统管理器，再在需要的服务中设置 `PassEnvironment=APP_PORT`。用户模式的继承行为保持不变。

## 下载与验证

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
