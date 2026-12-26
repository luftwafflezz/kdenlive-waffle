/*
    SPDX-FileCopyrightText: 2026 KdenLive-waffle contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QtGlobal>
#include <QtGui/qtguiglobal.h>

// Windows would need the Win32 handle extensions and a Direct3D 11 importer, and macOS a Metal one.
#if defined(Q_OS_LINUX) && QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>) && __has_include(<framework/mlt_vulkan_export.h>)
#define KDENLIVE_VULKAN_PREVIEW 1
#else
#define KDENLIVE_VULKAN_PREVIEW 0
#endif

#if KDENLIVE_VULKAN_PREVIEW

#include "scopes/sharedframe.h"

#include <QByteArray>
#include <QOpenGLContext>
#include <QOpenGLShaderProgram>
#include <QSize>
#include <QString>
#include <memory>

/** @class VulkanFrameImporter
 *  @brief Copies MLT's Vulkan frames into an OpenGL texture without going through the CPU.
 *
 * MLT's placebo module renders a frame into one of a few images whose memory and semaphores it exports as
 * file descriptors (see framework/mlt_vulkan_export.h). This class imports them with GL_EXT_memory_object_fd
 * and GL_EXT_semaphore_fd, and draws the image into a texture of its own that stays valid afterwards.
 *
 * The images are shared by all monitors, so update() renders, copies and gives the image back in one step
 * under a lock. No image is ever left waiting for a monitor.
 *
 * Each video widget owns one importer. All methods need the widget's OpenGL context to be current. That can be
 * a different one later, because a widget that moves to another window uses that window's context.
 *
 * Tested with Mesa's radeonsi and RADV. NVIDIA's Linux driver has the same extensions but is untested.
 */
class VulkanFrameImporter
{
public:
    enum class Result {
        Updated, ///< texture() has the new frame
        Busy,    ///< The GPU is still using all shared images. texture() is unchanged, try again soon
        Failed   ///< See error(). The GPU preview can't be used any more
    };

    VulkanFrameImporter();
    ~VulkanFrameImporter();

    /** @brief Check that the current OpenGL context can import Vulkan images.
     *  @param uuid receives the UUID of its GPU
     *  @returns an empty string, or what is missing */
    static QString checkContext(QByteArray *uuid);
    /** @brief Check that MLT published a Vulkan device that can export images and is the GPU with this UUID.
     *  @returns an empty string, or what is wrong */
    static QString checkDevice(const QByteArray &uuid);

    /** @brief Bring in a frame whose native format is mlt_image_vulkan */
    Result update(const SharedFrame &frame);
    /** @brief The last frame, as non linear R'G'B' that can be shown as is. 0 if there is none */
    GLuint texture() const { return m_texture; }
    QString error() const { return m_error; }
    /** @brief The context that our objects were last used in, or null if there are none */
    QOpenGLContext *context() const { return m_context; }
    /** @brief Delete all OpenGL objects */
    void release();

private:
    struct Functions;
    struct Slot
    {
        int epoch{0};
        GLuint memory{0};
        GLuint texture{0};
        GLuint ready{0};
        GLuint done{0};
    };

    bool setup();
    bool importSlot(const void *desc);
    void releaseImage(Slot &slot);
    void draw(GLuint source, const QSize &size, int curve);
    Result fail(const QString &error);

    std::unique_ptr<Functions> m_gl;
    std::unique_ptr<QOpenGLShaderProgram> m_shader;
    QOpenGLContext *m_context{nullptr};
    Slot m_slots[4];
    GLuint m_texture{0};
    QSize m_size;
    QString m_error;
};

#endif
