// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <cerrno>
#include <cstdint>
#include <memory>
#include <string>
#include <system_error>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "ObjectPolicy.h"
#include "cdl5-dma-proxy.h"

struct DmaParameters
{
    std::string dmaDevice = "/dev/cdl5_dma_proxy";
    std::string controlDevice = "/dev/cdl5_ctrl";

    bool operator==(const DmaParameters &) const = default;
};

// 连接资源在 Handle 工作线程创建；最后一个临时借用退出后按逆序释放。
// 打开 DMA 和控制字符设备；型号初始化及采集顺序由上层提供。
class DmaConnection final
{
public:
    DISABLE_COPY_MOVE(DmaConnection)

    static std::shared_ptr<DmaConnection> open(const DmaParameters &params)
    {
        if (params.dmaDevice.empty() || params.controlDevice.empty())
            throw std::system_error(EINVAL, std::generic_category(), "empty CDL5 device path");

        // 任一步失败都释放已经取得的文件描述符。
        auto conn = std::shared_ptr<DmaConnection>(new DmaConnection, [](DmaConnection *p) { delete p; });
        conn->dmaFd_ = ::open(params.dmaDevice.c_str(), O_RDONLY | O_CLOEXEC);
        if (conn->dmaFd_ < 0)
        {
            const int code = errno;
            throw std::system_error(code, std::generic_category(), "open DMA " + params.dmaDevice);
        }
        __u32 caps = 0;
        if (::ioctl(conn->dmaFd_, CDL5_DMA_CAPS, &caps) < 0)
            fail("ioctl DMA CAPS");
        if ((caps & 1u) == 0)
            throw std::system_error(ENOTSUP, std::generic_category(), "DMA WAIT_KEEP is required");
        if (::ioctl(conn->dmaFd_, CDL5_DMA_CAPACITY, &conn->capacity_) < 0)
            fail("ioctl DMA CAPACITY");
        if (conn->capacity_ == 0)
            throw std::system_error(EINVAL, std::generic_category(), "DMA capacity is zero");

        conn->controlFd_ = ::open(params.controlDevice.c_str(), O_RDWR | O_CLOEXEC);
        if (conn->controlFd_ < 0)
        {
            const int code = errno;
            throw std::system_error(code, std::generic_category(), "open CDL5 control " + params.controlDevice);
        }
        return conn;
    }

    // 描述符随连接存活，调用方只借用。
    int dmaDescriptor() const noexcept { return dmaFd_; }
    int controlDescriptor() const noexcept { return controlFd_; }
    std::uint32_t capacity() const noexcept { return capacity_; }

private:
    DmaConnection() = default;

    ~DmaConnection()
    {
        if (controlFd_ >= 0)
            ::close(controlFd_);
        if (dmaFd_ >= 0)
            ::close(dmaFd_);
    }

    [[noreturn]] static void fail(const char *operation)
    {
        const int code = errno;
        throw std::system_error(code, std::generic_category(), operation);
    }

    int dmaFd_ = -1;
    int controlFd_ = -1;
    __u32 capacity_ = 0;
};

static_assert(ValueObject<DmaParameters>);
static_assert(RestrictedStationaryObject<DmaConnection>);
