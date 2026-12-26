/*
    SPDX-FileCopyrightText: 2026 KdenLive-waffle contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "gpupreview.h"
#include "kdenlivesettings.h"
#include "vulkanframeimporter.h"

#include <QDebug>
#include <atomic>

static std::atomic_bool s_active{false};

bool GpuPreview::isRequested()
{
    const QByteArray env = qgetenv("KDENLIVE_WAFFLE_GPU");
    if (!env.isEmpty()) {
        return env != "0";
    }
    return KdenliveSettings::gpu_preview();
}

bool GpuPreview::isActive()
{
    return s_active.load();
}

#if KDENLIVE_VULKAN_PREVIEW

#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <mlt++/MltFilter.h>
#include <mlt++/MltProfile.h>

/** Tells MLT to create its device on the GPU that OpenGL uses. Without this it takes the fastest one, which
 *  on a laptop with two GPUs may not be the one that draws the window. */
static void selectVulkanDevice(const QByteArray &uuid)
{
    if (qEnvironmentVariableIsSet("MLT_VULKAN_VENDOR_ID") || qEnvironmentVariableIsSet("MLT_VULKAN_DEVICE_ID")) {
        return;
    }
    QVulkanInstance instance;
    instance.setApiVersion(QVersionNumber(1, 1));
    if (!instance.create()) {
        return;
    }
    auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(instance.getInstanceProcAddr("vkGetPhysicalDeviceProperties2"));
    uint32_t count = 0;
    instance.functions()->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, nullptr);
    QList<VkPhysicalDevice> devices(count);
    if (!getProperties || count == 0 || instance.functions()->vkEnumeratePhysicalDevices(instance.vkInstance(), &count, devices.data()) != VK_SUCCESS) {
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceIDProperties id{};
        id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
        VkPhysicalDeviceProperties2 properties{};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        properties.pNext = &id;
        getProperties(devices.at(i), &properties);
        if (uuid == QByteArrayView(reinterpret_cast<const char *>(id.deviceUUID), VK_UUID_SIZE)) {
            qputenv("MLT_VULKAN_VENDOR_ID", QByteArray::number(properties.properties.vendorID));
            qputenv("MLT_VULKAN_DEVICE_ID", QByteArray::number(properties.properties.deviceID));
            return;
        }
    }
}

void GpuPreview::init()
{
    if (!isRequested()) {
        return;
    }
    // Look at OpenGL first: if it can't import Vulkan images, there is no point in starting Vulkan.
    QByteArray uuid;
    QString error;
    {
        QOpenGLContext context;
        QOffscreenSurface surface;
        surface.create();
        if (!context.create() || !context.makeCurrent(&surface)) {
            error = QStringLiteral("cannot create an OpenGL context");
        } else {
            error = VulkanFrameImporter::checkContext(&uuid);
            context.doneCurrent();
        }
    }
    if (!error.isEmpty()) {
        disable(error);
        return;
    }
    const bool vendorSet = qEnvironmentVariableIsSet("MLT_VULKAN_VENDOR_ID");
    const bool deviceSet = qEnvironmentVariableIsSet("MLT_VULKAN_DEVICE_ID");
    selectVulkanDevice(uuid);
    {
        // Creating this filter makes the placebo module create its device and publish it.
        Mlt::Profile profile;
        Mlt::Filter filter(profile, "placebo.render");
    }
    // Don't pass our choice on to the programs we start
    if (!vendorSet) {
        qunsetenv("MLT_VULKAN_VENDOR_ID");
    }
    if (!deviceSet) {
        qunsetenv("MLT_VULKAN_DEVICE_ID");
    }
    error = VulkanFrameImporter::checkDevice(uuid);
    if (!error.isEmpty()) {
        disable(error);
        return;
    }
    // Read by MLT's avformat producer. It decodes on the CPU if Vulkan can't handle the format. This is not the
    // MLT_AVFORMAT_HWACCEL variable because rendering and other jobs run in child processes and would inherit it.
    mlt_properties_set(mlt_global_properties(), "avformat.hwaccel", "vulkan");
    s_active = true;
    qInfo() << "GPU preview: on, using Vulkan";
}

void GpuPreview::disable(const QString &reason)
{
    s_active = false;
    mlt_properties_set(mlt_global_properties(), "avformat.hwaccel", nullptr);
    qWarning().noquote() << "GPU preview: off for this session, using the CPU instead:" << reason;
}

#else

void GpuPreview::init()
{
    if (isRequested()) {
        disable(QStringLiteral("this build does not support it"));
    }
}

void GpuPreview::disable(const QString &reason)
{
    s_active = false;
    qWarning().noquote() << "GPU preview: off for this session, using the CPU instead:" << reason;
}

#endif
