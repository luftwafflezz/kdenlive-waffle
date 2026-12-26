/*
    SPDX-FileCopyrightText: 2026 KdenLive-waffle contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#include "vulkanframeimporter.h"

#if KDENLIVE_VULKAN_PREVIEW

#include <QMutex>
#include <QOpenGLExtraFunctions>
#include <QVector2D>

#include <framework/mlt_vulkan_export.h>
#include <mlt++/MltProperties.h>
#include <vulkan/vulkan.h>

#include <unistd.h>

#ifndef GL_EXT_memory_object
#define GL_DEDICATED_MEMORY_OBJECT_EXT 0x9581
#define GL_NUM_DEVICE_UUIDS_EXT 0x9596
#define GL_DEVICE_UUID_EXT 0x9597
#define GL_LAYOUT_SHADER_READ_ONLY_EXT 0x9591
#endif
#ifndef GL_EXT_memory_object_fd
#define GL_HANDLE_TYPE_OPAQUE_FD_EXT 0x9586
#endif
#ifndef GL_RGB10_A2
#define GL_RGB10_A2 0x8059
#endif
#ifndef GL_RGBA16F
#define GL_RGBA16F 0x881A
#endif

struct VulkanFrameImporter::Functions
{
    void(QOPENGLF_APIENTRYP createMemoryObjects)(GLsizei, GLuint *);
    void(QOPENGLF_APIENTRYP deleteMemoryObjects)(GLsizei, const GLuint *);
    void(QOPENGLF_APIENTRYP memoryObjectParameteriv)(GLuint, GLenum, const GLint *);
    void(QOPENGLF_APIENTRYP importMemoryFd)(GLuint, quint64, GLenum, GLint);
    void(QOPENGLF_APIENTRYP texStorageMem2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLuint, quint64);
    void(QOPENGLF_APIENTRYP genSemaphores)(GLsizei, GLuint *);
    void(QOPENGLF_APIENTRYP deleteSemaphores)(GLsizei, const GLuint *);
    void(QOPENGLF_APIENTRYP importSemaphoreFd)(GLuint, GLenum, GLint);
    void(QOPENGLF_APIENTRYP waitSemaphore)(GLuint, GLuint, const GLuint *, GLuint, const GLuint *, const GLenum *);
    void(QOPENGLF_APIENTRYP signalSemaphore)(GLuint, GLuint, const GLuint *, GLuint, const GLuint *, const GLenum *);

    bool resolve(QOpenGLContext *context)
    {
        bool ok = true;
        const auto load = [&](auto &function, const char *name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(context->getProcAddress(name));
            ok = ok && function;
        };
        load(createMemoryObjects, "glCreateMemoryObjectsEXT");
        load(deleteMemoryObjects, "glDeleteMemoryObjectsEXT");
        load(memoryObjectParameteriv, "glMemoryObjectParameterivEXT");
        load(importMemoryFd, "glImportMemoryFdEXT");
        load(texStorageMem2D, "glTexStorageMem2DEXT");
        load(genSemaphores, "glGenSemaphoresEXT");
        load(deleteSemaphores, "glDeleteSemaphoresEXT");
        load(importSemaphoreFd, "glImportSemaphoreFdEXT");
        load(waitSemaphore, "glWaitSemaphoreEXT");
        load(signalSemaphore, "glSignalSemaphoreEXT");
        return ok;
    }
};

// We are the only user of the export interface and never draw from two monitors at once, so one side is enough.
static const int SIDE = 0;
// Serialises all use of the export interface, and protects the variables below.
static QMutex s_mutex;
static int s_attached = 0;
// The module recreates its images when the picture size changes, and the new ones can get the same fd numbers.
// So imports are only valid for the epoch they were made in, which changes with the size.
static int s_epoch = 1;
static QSize s_requestedSize;

static mlt_properties publishedDevice()
{
    return static_cast<mlt_properties>(mlt_properties_get_data(mlt_global_properties(), "placebo.vulkan", nullptr));
}

static const mlt_vulkan_export_api *exportApi()
{
    mlt_properties device = publishedDevice();
    auto *api = device ? static_cast<const mlt_vulkan_export_api *>(mlt_properties_get_data(device, "export_api", nullptr)) : nullptr;
    return api && api->size >= int(sizeof(mlt_vulkan_export_api)) ? api : nullptr;
}

static void clearErrors(QOpenGLFunctions *f)
{
    // The limit is for a lost context, which reports an error every time
    for (int i = 0; i < 16 && f->glGetError() != GL_NO_ERROR; i++) {
    }
}

VulkanFrameImporter::VulkanFrameImporter()
    : m_gl(new Functions)
{
    static_assert(std::size(decltype(m_slots){}) >= MLT_VULKAN_EXPORT_SLOTS);
}

VulkanFrameImporter::~VulkanFrameImporter() = default;

QString VulkanFrameImporter::checkContext(QByteArray *uuid)
{
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (context->isOpenGLES()) {
        return QStringLiteral("it needs desktop OpenGL");
    }
    for (const char *extension : {"GL_EXT_memory_object", "GL_EXT_memory_object_fd", "GL_EXT_semaphore", "GL_EXT_semaphore_fd"}) {
        if (!context->hasExtension(extension)) {
            return QStringLiteral("the OpenGL driver has no %1").arg(QLatin1String(extension));
        }
    }
    Functions functions;
    void(QOPENGLF_APIENTRYP getUnsignedBytei)(GLenum, GLuint, GLubyte *);
    getUnsignedBytei = reinterpret_cast<decltype(getUnsignedBytei)>(context->getProcAddress("glGetUnsignedBytei_vEXT"));
    if (!functions.resolve(context) || !getUnsignedBytei) {
        return QStringLiteral("OpenGL functions are missing");
    }
    GLint count = 0;
    context->functions()->glGetIntegerv(GL_NUM_DEVICE_UUIDS_EXT, &count);
    if (count != 1) {
        return QStringLiteral("OpenGL does not run on exactly one GPU");
    }
    uuid->fill('\0', VK_UUID_SIZE);
    getUnsignedBytei(GL_DEVICE_UUID_EXT, 0, reinterpret_cast<GLubyte *>(uuid->data()));
    return {};
}

QString VulkanFrameImporter::checkDevice(const QByteArray &uuid)
{
    mlt_properties device = publishedDevice();
    if (!device) {
        return QStringLiteral("MLT has no Vulkan device (is its placebo module installed?)");
    }
    if (!exportApi()) {
        return QStringLiteral("MLT cannot export Vulkan images");
    }
    auto getInstanceProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(mlt_properties_get_data(device, "get_proc_addr", nullptr));
    auto instance = static_cast<VkInstance>(mlt_properties_get_data(device, "instance", nullptr));
    auto physicalDevice = static_cast<VkPhysicalDevice>(mlt_properties_get_data(device, "phys_dev", nullptr));
    auto getProperties =
        getInstanceProc ? reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(getInstanceProc(instance, "vkGetPhysicalDeviceProperties2")) : nullptr;
    if (!getProperties) {
        return QStringLiteral("cannot identify the Vulkan device");
    }
    VkPhysicalDeviceIDProperties id{};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 properties{};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &id;
    getProperties(physicalDevice, &properties);
    if (uuid != QByteArrayView(reinterpret_cast<const char *>(id.deviceUUID), VK_UUID_SIZE)) {
        return QStringLiteral("OpenGL and Vulkan use different GPUs (Vulkan uses %1)").arg(QString::fromUtf8(properties.properties.deviceName));
    }
    return {};
}

bool VulkanFrameImporter::setup()
{
    QOpenGLContext *context = QOpenGLContext::currentContext();
    QByteArray uuid;
    m_error = checkContext(&uuid);
    if (m_error.isEmpty()) {
        m_error = checkDevice(uuid);
    }
    if (!m_error.isEmpty()) {
        return false;
    }
    m_gl->resolve(context);
    m_shader.reset(new QOpenGLShaderProgram);
    m_shader->addShaderFromSourceCode(QOpenGLShader::Vertex, "attribute highp vec2 vertex;"
                                                             "varying highp vec2 coordinates;"
                                                             "void main(void) {"
                                                             "  gl_Position = vec4(vertex * 2.0 - 1.0, 0.0, 1.0);"
                                                             "  coordinates = vertex;"
                                                             "}");
    // The exported picture is scRGB: linear, BT.709 primaries, 1.0 is 80 nits. SDR white is 203 nits there, and
    // black is the 0.005 nits that the module sets for the display. Undo the curve that libplacebo applied
    // between those two, to get the same R'G'B' values as a CPU frame.
    m_shader->addShaderFromSourceCode(QOpenGLShader::Fragment,
                                      "uniform sampler2D tex;"
                                      "uniform int curve;"
                                      "varying highp vec2 coordinates;"
                                      "void main(void) {"
                                      "  highp vec3 light = clamp(texture2D(tex, coordinates).rgb * (80.0 / 203.0), 0.0, 1.0);"
                                      "  highp float minimum = 0.005 / 203.0;"
                                      "  highp vec3 color;"
                                      "  if (curve == 0) {" // BT.1886
                                      "    highp float black = pow(minimum, 1.0 / 2.4);"
                                      "    color = (pow(light, vec3(1.0 / 2.4)) - black) / (1.0 - black);"
                                      "  } else {"
                                      "    light = clamp((light - minimum) / (1.0 - minimum), 0.0, 1.0);"
                                      "    if (curve == 1) {" // sRGB
                                      "      color = mix(light * 12.92, 1.055 * pow(light, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, light));"
                                      "    } else {" // plain gamma, times ten
                                      "      color = pow(light, vec3(10.0 / float(curve)));"
                                      "    }"
                                      "  }"
                                      "  gl_FragColor = vec4(clamp(color, 0.0, 1.0), 1.0);"
                                      "}");
    if (!m_shader->link()) {
        m_error = QStringLiteral("the colour conversion shader does not work");
        return false;
    }
    m_context = context;
    if (s_attached++ == 0) {
        exportApi()->attach(SIDE);
    }
    return true;
}

void VulkanFrameImporter::releaseImage(Slot &slot)
{
    if (slot.texture) {
        m_context->functions()->glDeleteTextures(1, &slot.texture);
        slot.texture = 0;
    }
    if (slot.memory) {
        m_gl->deleteMemoryObjects(1, &slot.memory);
        slot.memory = 0;
    }
    slot.epoch = 0;
}

void VulkanFrameImporter::release()
{
    if (!m_context) {
        return;
    }
    QMutexLocker lock(&s_mutex);
    QOpenGLFunctions *f = m_context->functions();
    for (Slot &slot : m_slots) {
        releaseImage(slot);
        if (slot.ready) {
            m_gl->deleteSemaphores(1, &slot.ready);
        }
        if (slot.done) {
            m_gl->deleteSemaphores(1, &slot.done);
        }
        slot = Slot();
    }
    if (m_texture) {
        f->glDeleteTextures(1, &m_texture);
        m_texture = 0;
    }
    m_size = QSize();
    m_shader.reset();
    m_context = nullptr;
    if (--s_attached == 0) {
        if (const mlt_vulkan_export_api *api = exportApi()) {
            api->detach(SIDE);
        }
    }
}

bool VulkanFrameImporter::importSlot(const void *data)
{
    const auto &desc = *static_cast<const mlt_vulkan_export_desc *>(data);
    Slot &slot = m_slots[desc.slot];
    QOpenGLFunctions *f = m_context->functions();
    clearErrors(f);

    // OpenGL takes ownership of a file descriptor that it imports, so give it a copy.
    const auto importFd = [](void *handle, auto import) {
        const int fd = dup(int(reinterpret_cast<intptr_t>(handle)));
        if (fd < 0) {
            return false;
        }
        import(fd);
        return true;
    };
    const auto importSemaphore = [&](GLuint &semaphore, void *handle) {
        if (semaphore) {
            return true;
        }
        m_gl->genSemaphores(1, &semaphore);
        return importFd(handle, [&](int fd) { m_gl->importSemaphoreFd(semaphore, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd); });
    };
    if (!importSemaphore(slot.ready, desc.side[SIDE].ready) || !importSemaphore(slot.done, desc.side[SIDE].done)) {
        return false;
    }
    if (slot.epoch == s_epoch) {
        return f->glGetError() == GL_NO_ERROR;
    }
    releaseImage(slot);
    m_gl->createMemoryObjects(1, &slot.memory);
    const GLint dedicated = GL_TRUE;
    m_gl->memoryObjectParameteriv(slot.memory, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
    if (!importFd(desc.memory, [&](int fd) { m_gl->importMemoryFd(slot.memory, desc.memory_size, GL_HANDLE_TYPE_OPAQUE_FD_EXT, fd); })) {
        return false;
    }
    f->glGenTextures(1, &slot.texture);
    f->glBindTexture(GL_TEXTURE_2D, slot.texture);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    m_gl->texStorageMem2D(GL_TEXTURE_2D, 1, GL_RGBA16F, desc.width, desc.height, slot.memory, 0);
    if (f->glGetError() != GL_NO_ERROR) {
        return false;
    }
    slot.epoch = s_epoch;
    return true;
}

/** @brief The curve that MLT's placebo module decoded a frame with, as the number that our shader uses.
 *  The CPU path shows a clip's values as they are, whatever its transfer tag says. So must we. */
static int shaderCurve(int colorTrc)
{
    switch (colorTrc) {
    case mlt_color_trc_iec61966_2_1:
        return 1;
    case mlt_color_trc_gamma22:
        return 22;
    case mlt_color_trc_gamma28:
        return 28;
    default:
        return 0;
    }
}

void VulkanFrameImporter::draw(GLuint source, const QSize &size, int curve)
{
    QOpenGLFunctions *f = m_context->functions();
    if (!m_texture || m_size != size) {
        if (m_texture) {
            f->glDeleteTextures(1, &m_texture);
        }
        f->glGenTextures(1, &m_texture);
        f->glBindTexture(GL_TEXTURE_2D, m_texture);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        // 10 bits per channel, so that converting from linear light doesn't add banding
        f->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, size.width(), size.height(), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        m_size = size;
    }
    GLint oldFramebuffer = 0;
    GLint oldViewport[4];
    f->glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFramebuffer);
    f->glGetIntegerv(GL_VIEWPORT, oldViewport);
    const GLenum capabilities[] = {GL_SCISSOR_TEST, GL_BLEND, GL_DEPTH_TEST, GL_CULL_FACE, GL_STENCIL_TEST};
    bool enabled[std::size(capabilities)];
    for (size_t i = 0; i < std::size(capabilities); i++) {
        enabled[i] = f->glIsEnabled(capabilities[i]);
        f->glDisable(capabilities[i]);
    }

    // Unlike the other objects, contexts don't share these. So don't keep it.
    GLuint framebuffer = 0;
    f->glGenFramebuffers(1, &framebuffer);
    f->glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    f->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_texture, 0);
    f->glViewport(0, 0, size.width(), size.height());
    f->glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    f->glBindBuffer(GL_ARRAY_BUFFER, 0);
    f->glActiveTexture(GL_TEXTURE0);
    f->glBindTexture(GL_TEXTURE_2D, source);
    static const QVector2D vertices[] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    m_shader->bind();
    m_shader->setUniformValue("tex", 0);
    m_shader->setUniformValue("curve", curve);
    const int vertexLocation = m_shader->attributeLocation("vertex");
    m_shader->enableAttributeArray(vertexLocation);
    m_shader->setAttributeArray(vertexLocation, vertices);
    f->glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    m_shader->disableAttributeArray(vertexLocation);
    m_shader->release();
    f->glBindTexture(GL_TEXTURE_2D, 0);

    f->glBindFramebuffer(GL_FRAMEBUFFER, GLuint(oldFramebuffer));
    f->glDeleteFramebuffers(1, &framebuffer);
    f->glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
    for (size_t i = 0; i < std::size(capabilities); i++) {
        if (enabled[i]) {
            f->glEnable(capabilities[i]);
        }
    }
}

VulkanFrameImporter::Result VulkanFrameImporter::fail(const QString &error)
{
    m_error = error;
    return Result::Failed;
}

VulkanFrameImporter::Result VulkanFrameImporter::update(const SharedFrame &frame)
{
    QOpenGLContext *context = QOpenGLContext::currentContext();
    if (m_context && m_context != context) {
        if (!QOpenGLContext::areSharing(m_context, context)) {
            return fail(QStringLiteral("the windows don't share their OpenGL objects"));
        }
        m_context = context;
    }
    QMutexLocker lock(&s_mutex);
    if (!m_context && !setup()) {
        return Result::Failed;
    }
    const mlt_vulkan_export_api *api = exportApi();
    // The frame's image is this struct, not pixels. MLT only takes a non const pointer to update its semaphores.
    auto *image = reinterpret_cast<mlt_vulkan_image *>(const_cast<uint8_t *>(frame.get_image(mlt_image_vulkan)));
    if (!api || !image) {
        return fail(QStringLiteral("the frame has no Vulkan image"));
    }
    QSize size(image->width - image->crop_left - image->crop_right, image->height - image->crop_top - image->crop_bottom);
    if (image->rotation == 90 || image->rotation == 270) {
        size.transpose();
    }
    if (size != s_requestedSize) {
        s_requestedSize = size;
        s_epoch++;
    }

    mlt_vulkan_export_params params{};
    params.size = sizeof(params);
    // The monitor shows SDR, so have HDR clips mapped to it.
    params.tone_mapping = 1;
    params.max_display_nits = 203;
#ifdef MLT_VULKAN_EXPORT_KEEP_SDR_PRIMARIES
    // The CPU path and rendering don't convert primaries, for example those of SD clips.
    params.keep_sdr_primaries = 1;
#endif
    mlt_vulkan_export_desc desc{};
    desc.size = sizeof(desc);
    if (api->render(image, &params, &desc) != 0) {
        // Also happens when no image is free and none was rendered before. The owner gives up after a while.
        return Result::Busy;
    }
    if (desc.slot < 0 || desc.slot >= MLT_VULKAN_EXPORT_SLOTS || !desc.side[SIDE].armed || desc.generation <= api->seen(SIDE, desc.slot)) {
        // This is an older picture, whose semaphore was already waited for. Waiting again would hang the GPU.
        return Result::Busy;
    }
    if (!desc.handle_is_fd || !importSlot(&desc)) {
        return fail(QStringLiteral("OpenGL cannot import the Vulkan image"));
    }

    const Slot &slot = m_slots[desc.slot];
    QOpenGLExtraFunctions *f = m_context->extraFunctions();
    const GLenum layout = GL_LAYOUT_SHADER_READ_ONLY_EXT;
    m_gl->waitSemaphore(slot.ready, 0, nullptr, 1, &slot.texture, &layout);
    draw(slot.texture, QSize(desc.width, desc.height), shaderCurve(image->color_trc));
    m_gl->signalSemaphore(slot.done, 0, nullptr, 1, &slot.texture, &layout);
    // MLT's next render may wait for the done semaphore, so the signal has to reach the driver's queue before
    // submitted(). glFlush alone doesn't ensure that: Mesa can run it later on another thread. Asking for the
    // state of a fence makes this thread catch up, but doesn't wait for the GPU.
    GLsync fence = f->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    f->glFlush();
    f->glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
    f->glDeleteSync(fence);
    api->submitted(SIDE, desc.slot, desc.generation);
    if (f->glGetError() != GL_NO_ERROR) {
        return fail(QStringLiteral("OpenGL cannot draw the Vulkan image"));
    }
    return Result::Updated;
}

#endif
