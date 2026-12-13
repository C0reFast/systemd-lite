systemd-lite 是用于单容器多服务的静态 Linux 服务管理器，支持以 PID 1 运行，提供原生 systemctl 和 busctl 所需的一部分 systemd 接口。

- x86_64 选择 amd64，AArch64 选择 arm64。
- 下载对应文件和 SHA256SUMS，在下载目录执行 `sha256sum --ignore-missing -c SHA256SUMS`。
- 静态程序包解压后可用 `./systemd-lite --version` 查看版本。
- Debian 13 基础镜像归档可用 `docker load -i 文件名` 加载，内含 systemctl、D-Bus 和 systemd-lite。七服务应用示例需使用源码中的 `examples/services.Dockerfile` 构建。

首次发布包含依赖排序、进程接管、通知、自动重启、socket、timer、path、瞬态单元与有限的 unit 文件管理。使用前请核对源码中的 docs/COMPATIBILITY.md 和 docs/GAPS.md，尤其是无 cgroup 的进程归属限制及不支持的沙箱设置。
