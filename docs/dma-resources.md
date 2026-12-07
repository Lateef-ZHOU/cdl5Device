# DMA 连接资源边界

`DmaParameters` 提供两个字符设备路径，默认是 `/dev/cdl5_dma_proxy` 和 `/dev/cdl5_ctrl`。

先用 `O_RDONLY | O_CLOEXEC` 打开 DMA 字符设备并核对 WAIT_KEEP 能力和非零缓冲容量，再以 `O_RDWR | O_CLOEXEC` 独占打开控制字符设备。失败时回收已取得的描述符并保留原始 errno，正常释放按相反顺序关闭。

`cdl5_ctrl` 通过设备树认领 FPGA 控制页。`CDL5_CTRL_QUERY` 一次返回 ADC、JESD、采集状态及整组活动配置。`CDL5_CTRL_COMMAND` 按操作码提交写入。Handle 在连接时按需提交 ADC AC 请求，开采前查询并按需合并写入频点与累积次数。DMA 提交、等待、读取及复位走 DMA 代理。

资源在 Handle 工作线程创建。临时共享借用可以在任一线程释放。同步 stop 返回前结束回调并释放连接。描述符只在连接寿命内借用，由连接对象关闭。

必须先停止传输及回调，再释放资源。驱动 WAIT_KEEP 持有互斥锁，RESET 不能越过正在等待的 ioctl；FPGA 停止命令也不等于立即停止在途帧。具体采集与取消顺序见 [采集协议](acquisition.md)。

## ARM 资源测试

已有板卡 SDK 容器 `lidar-arm-runtime-sdk:20261030` 内执行 `sh /src/tests/build-arm.sh`，挂载：

- `/src`：本仓源码（只读即可）。
- `/proxy`：DmaProxy 共享 ABI 头所在目录。
- `/ctrl`：PetaLinux 的 `cdl5-ctrl` 配方下的 `files` 目录。
- `/handle`：固定版本 HandleCore 源码。
- `/work`：已有 board-runtime-20261030 SDK / glibc sysroot。
- `/out`：可写测试产物目录。

脚本使用板卡 SDK 中与旧 glibc 匹配的 Qt Core、C++ 标准库和启动对象，构建 `cdl5_dma_connection_probe-arm64` 与 `cdl5_dma_capture_probe-arm64`。测试替换两个设备的系统调用，覆盖独占打开失败后的回收、原始 errno、AC 确认、配置回读、采集、关闭和重开。
