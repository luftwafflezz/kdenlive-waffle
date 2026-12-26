/*
    SPDX-FileCopyrightText: 2023 Meltytech, LLC
    SPDX-License-Identifier: GPL-3.0-or-later
*/

#include "openglvideowidget.h"
#include "core.h"
#include "gpupreview.h"
#include "profiles/profilemodel.hpp"

#if QT_CONFIG(opengles2)
#include <QOpenGLFunctions_ES2>
#else
#include <QOpenGLFunctions_1_1>
#include <QOpenGLFunctions_3_2_Core>
#endif
#include <QOpenGLVersionFunctionsFactory>
#include <mlt++/MltConsumer.h>
#include <utility>

#ifdef QT_NO_DEBUG
#define check_error(fn)                                                                                                                                        \
    {                                                                                                                                                          \
    }
#else
#define check_error(fn)                                                                                                                                        \
    {                                                                                                                                                          \
        int err = fn->glGetError();                                                                                                                            \
        if (err != GL_NO_ERROR) {                                                                                                                              \
            qDebug() << "GL error" << Qt::hex << err << Qt::dec << "at" << __FILE__ << ":" << __LINE__;                                                        \
        }                                                                                                                                                      \
    }
#endif

OpenGLVideoWidget::OpenGLVideoWidget(int id, QObject *parent)
    : VideoWidget{id, parent}
    , m_quickContext(nullptr)
    , m_isThreadedOpenGL(false)
{
    m_renderTexture[0] = m_renderTexture[1] = m_renderTexture[2] = 0;
    m_displayTexture[0] = m_displayTexture[1] = m_displayTexture[2] = 0;
}

OpenGLVideoWidget::~OpenGLVideoWidget()
{
    qDebug() << "begin";
#if KDENLIVE_VULKAN_PREVIEW
    releaseImporter();
#endif
    if (m_renderTexture[0] && m_displayTexture[0] && m_context) {
        m_context->makeCurrent(&m_offscreenSurface);
        m_context->functions()->glDeleteTextures(3, m_renderTexture);
        if (m_displayTexture[0] && m_displayTexture[1] && m_displayTexture[2]) m_context->functions()->glDeleteTextures(3, m_displayTexture);
        m_context->doneCurrent();
    }
}

void OpenGLVideoWidget::initialize()
{
    qDebug() << "begin";
    auto context = static_cast<QOpenGLContext *>(quickWindow()->rendererInterface()->getResource(quickWindow(), QSGRendererInterface::OpenGLContextResource));
    m_quickContext = context;
#if KDENLIVE_VULKAN_PREVIEW
    // The context belongs to our window, which can go away before us
    connect(
        context, &QOpenGLContext::aboutToBeDestroyed, this,
        [this, context]() {
            if (m_importer.context() == context) {
                releaseImporter();
            }
        },
        Qt::DirectConnection);
#endif

    if (!m_offscreenSurface.isValid()) {
        m_offscreenSurface.setFormat(context->format());
        m_offscreenSurface.create();
    }
    Q_ASSERT(m_offscreenSurface.isValid());

    initializeOpenGLFunctions();
    qDebug() << "OpenGL vendor" << QString::fromUtf8((const char *)glGetString(GL_VENDOR));
    qDebug() << "OpenGL renderer" << QString::fromUtf8((const char *)glGetString(GL_RENDERER));
    qDebug() << "OpenGL threaded?" << context->supportsThreadedOpenGL();
    qDebug() << "OpenGL ES?" << context->isOpenGLES();
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &m_maxTextureSize);
    qDebug() << "OpenGL maximum texture size =" << m_maxTextureSize;
    GLint dims[2];
    glGetIntegerv(GL_MAX_VIEWPORT_DIMS, &dims[0]);
    qDebug() << "OpenGL maximum viewport size =" << dims[0] << "x" << dims[1];

    createShader();

    qDebug() << "end";
    VideoWidget::initialize();
}

void OpenGLVideoWidget::createShader()
{
    m_shader.reset(new QOpenGLShaderProgram);
    m_shader->addShaderFromSourceCode(QOpenGLShader::Vertex, "uniform highp mat4 projection;"
                                                             "uniform highp mat4 modelView;"
                                                             "attribute highp vec4 vertex;"
                                                             "attribute highp vec2 texCoord;"
                                                             "varying highp vec2 coordinates;"
                                                             "void main(void) {"
                                                             "  gl_Position = projection * modelView * vertex;"
                                                             "  coordinates = texCoord;"
                                                             "}");
    m_shader->addShaderFromSourceCode(QOpenGLShader::Fragment,
                                      "uniform sampler2D Ytex, Utex, Vtex;"
                                      "uniform lowp int colorspace;"
                                      "varying highp vec2 coordinates;"
                                      "void main(void) {"
                                      "  mediump vec3 texel;"
                                      "  texel.r = texture2D(Ytex, coordinates).r -  16.0/255.0;" // Y
                                      "  texel.g = texture2D(Utex, coordinates).r - 128.0/255.0;" // U
                                      "  texel.b = texture2D(Vtex, coordinates).r - 128.0/255.0;" // V
                                      "  mediump mat3 coefficients;"
                                      "  if (colorspace == 601) {"
                                      "    coefficients = mat3("
                                      "      1.1643,  1.1643,  1.1643," // column 1
                                      "      0.0,    -0.39173, 2.017,"  // column 2
                                      "      1.5958, -0.8129,  0.0);"   // column 3
                                      "  } else {"                      // ITU-R 709
                                      "    coefficients = mat3("
                                      "      1.1643, 1.1643, 1.1643," // column 1
                                      "      0.0,   -0.213,  2.112,"  // column 2
                                      "      1.793, -0.533,  0.0);"   // column 3
                                      "  }"
                                      "  gl_FragColor = vec4(coefficients * texel, 1.0);"
                                      "}");
    m_shader->link();
    m_textureLocation[0] = m_shader->uniformLocation("Ytex");
    m_textureLocation[1] = m_shader->uniformLocation("Utex");
    m_textureLocation[2] = m_shader->uniformLocation("Vtex");
    m_colorspaceLocation = m_shader->uniformLocation("colorspace");
    m_projectionLocation = m_shader->uniformLocation("projection");
    m_modelViewLocation = m_shader->uniformLocation("modelView");
    m_vertexLocation = m_shader->attributeLocation("vertex");
    m_texCoordLocation = m_shader->attributeLocation("texCoord");

#if KDENLIVE_VULKAN_PREVIEW
    // Same vertex shader and locations as above, for frames that are R'G'B' already
    m_rgbShader.reset(new QOpenGLShaderProgram);
    m_rgbShader->addShaderFromSourceCode(QOpenGLShader::Vertex, m_shader->shaders().constFirst()->sourceCode());
    m_rgbShader->addShaderFromSourceCode(QOpenGLShader::Fragment, "uniform sampler2D tex;"
                                                                  "varying highp vec2 coordinates;"
                                                                  "void main(void) {"
                                                                  "  gl_FragColor = vec4(texture2D(tex, coordinates).rgb, 1.0);"
                                                                  "}");
    m_rgbShader->bindAttributeLocation("vertex", m_vertexLocation);
    m_rgbShader->bindAttributeLocation("texCoord", m_texCoordLocation);
    m_rgbShader->link();
#endif
}

#if KDENLIVE_VULKAN_PREVIEW
void OpenGLVideoWidget::releaseImporter()
{
    QOpenGLContext *context = m_importer.context();
    if (!context) {
        return;
    }
    QOpenGLContext *previous = QOpenGLContext::currentContext();
    QSurface *previousSurface = previous ? previous->surface() : nullptr;
    if (context->makeCurrent(&m_offscreenSurface)) {
        m_importer.release();
        context->doneCurrent();
    }
    if (previous) {
        previous->makeCurrent(previousSurface);
    }
    m_gpuFramePending = true;
}

bool OpenGLVideoWidget::updateGpuFrame()
{
    m_mutex.lock();
    const SharedFrame frame = m_sharedFrame;
    const bool pending = m_gpuFramePending;
    m_gpuFramePending = false;
    m_mutex.unlock();
    if (!frame.is_valid() || frame.get_image_format() != mlt_image_vulkan || !GpuPreview::isActive()) {
        return false;
    }
    if (pending) {
        quickWindow()->beginExternalCommands();
        VulkanFrameImporter::Result result = m_importer.update(frame);
        quickWindow()->endExternalCommands();
        if (result == VulkanFrameImporter::Result::Busy) {
            if (++m_gpuBusyCount < 200) {
                m_mutex.lock();
                m_gpuFramePending = true;
                m_mutex.unlock();
                QTimer::singleShot(5, quickWindow(), &QQuickWindow::update);
            } else {
                result = VulkanFrameImporter::Result::Failed;
            }
        } else {
            m_gpuBusyCount = 0;
        }
        if (result == VulkanFrameImporter::Result::Failed) {
            GpuPreview::disable(m_importer.error().isEmpty() ? QStringLiteral("the GPU did not finish a frame in time") : m_importer.error());
            m_importer.release();
            m_gpuBusyCount = 0;
            return false;
        }
    }
    return m_importer.texture() != 0;
}
#endif

static void uploadTextures(QOpenGLContext *context, const SharedFrame &frame, GLuint texture[], bool nearestNeighborInterpolation)
{
    int width = frame.get_image_width();
    int height = frame.get_image_height();
    const uint8_t *image = frame.get_image(mlt_image_yuv420p);
    QOpenGLFunctions *f = context->functions();

    // The planes of pixel data may not be a multiple of the default 4 bytes.
    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // Upload each plane of YUV to a texture.
    if (texture[0]) f->glDeleteTextures(3, texture);
    check_error(f);
    f->glGenTextures(3, texture);
    check_error(f);
    int interpolation = nearestNeighborInterpolation ? GL_NEAREST : GL_LINEAR;

    f->glBindTexture(GL_TEXTURE_2D, texture[0]);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width, height, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, image);
    check_error(f);

    f->glBindTexture(GL_TEXTURE_2D, texture[1]);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width / 2, height / 2, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, image + width * height);
    check_error(f);

    f->glBindTexture(GL_TEXTURE_2D, texture[2]);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, interpolation);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    check_error(f);
    f->glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, width / 2, height / 2, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, image + width * height + width / 2 * height / 2);
    check_error(f);
    // Restore the default pixel alignment .
    f->glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

void OpenGLVideoWidget::renderVideo()
{
    auto context = static_cast<QOpenGLContext *>(quickWindow()->rendererInterface()->getResource(quickWindow(), QSGRendererInterface::OpenGLContextResource));
    if (!m_quickContext) {
        qDebug() << "No quickContext";
        return;
    }
    if (!context->isValid()) {
        qDebug() << "No QSGRendererInterface::OpenGLContextResource";
        return;
    }
#ifndef QT_NO_DEBUG
    QOpenGLFunctions *f = context->functions();
#endif
    float width = this->width() * devicePixelRatioF();
    float height = this->height() * devicePixelRatioF();

    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glViewport(0, qRound(m_displayRulerHeight * devicePixelRatioF() * 0.5), int(width), int(height));
    check_error(f);

    bool gpuFrame = false;
#if KDENLIVE_VULKAN_PREVIEW
    gpuFrame = updateGpuFrame();
    if (!gpuFrame && m_gpuBusyCount > 0) {
        // The first frame is on its way
        return;
    }
#endif

    if (!gpuFrame && !m_isThreadedOpenGL) {
        m_mutex.lock();
        if (!m_sharedFrame.is_valid()) {
            m_mutex.unlock();
            return;
        }
        uploadTextures(context, m_sharedFrame, m_displayTexture, m_nearestNeighborInterpolation);
        m_mutex.unlock();
    }

    if (!gpuFrame && !m_displayTexture[0]) {
        return;
    }
    quickWindow()->beginExternalCommands();
    QOpenGLShaderProgram *shader = m_shader.get();
    GLuint textures[3] = {m_displayTexture[0], m_displayTexture[1], m_displayTexture[2]};
#if KDENLIVE_VULKAN_PREVIEW
    if (gpuFrame) {
        shader = m_rgbShader.get();
        textures[0] = m_importer.texture();
        textures[1] = textures[2] = 0;
    }
#endif
    // Bind textures.
    for (int i = 0; i < 3; ++i) {
        if (textures[i]) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, textures[i]);
            check_error(f);
        }
    }

    // Init shader program.
    shader->bind();
    int projectionLocation = m_projectionLocation;
    int modelViewLocation = m_modelViewLocation;
    if (gpuFrame) {
        const int interpolation = m_nearestNeighborInterpolation ? GL_NEAREST : GL_LINEAR;
        glActiveTexture(GL_TEXTURE0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, interpolation);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, interpolation);
        shader->setUniformValue("tex", 0);
        projectionLocation = shader->uniformLocation("projection");
        modelViewLocation = shader->uniformLocation("modelView");
    } else {
        shader->setUniformValue(m_textureLocation[0], 0);
        shader->setUniformValue(m_textureLocation[1], 1);
        shader->setUniformValue(m_textureLocation[2], 2);
        shader->setUniformValue(m_colorspaceLocation, pCore->getCurrentProfile()->colorspace());
    }
    check_error(f);

    // Setup an orthographic projection.
    QMatrix4x4 projection;
    projection.scale(2.0f / width, 2.0f / height);
    shader->setUniformValue(projectionLocation, projection);
    check_error(f);

    // Set model view.
    QMatrix4x4 modelView;
    if (!m_monitorOffset.isNull()) {
        modelView.translate(m_monitorOffset.x() * devicePixelRatioF(), -m_monitorOffset.y() * devicePixelRatioF());
    }
    if (m_rect.width() > 0.0 && zoom() > 0.0) {
        if (offset().x() || offset().y()) modelView.translate(-offset().x() * devicePixelRatioF(), offset().y() * devicePixelRatioF());
        modelView.scale(zoom(), zoom());
    }
    shader->setUniformValue(modelViewLocation, modelView);
    check_error(f);

    // Provide vertices of triangle strip.
    QVector<QVector2D> vertices;
    width = m_rect.width() * devicePixelRatioF();
    height = m_rect.height() * devicePixelRatioF();
    vertices << QVector2D(-width / 2.0f, -height / 2.0f);
    vertices << QVector2D(-width / 2.0f, height / 2.0f);
    vertices << QVector2D(width / 2.0f, -height / 2.0f);
    vertices << QVector2D(width / 2.0f, height / 2.0f);
    shader->enableAttributeArray(m_vertexLocation);
    check_error(f);
    shader->setAttributeArray(m_vertexLocation, vertices.constData());
    check_error(f);

    // Provide texture coordinates.
    QVector<QVector2D> texCoord;
    texCoord << QVector2D(0.0f, 1.0f);
    texCoord << QVector2D(0.0f, 0.0f);
    texCoord << QVector2D(1.0f, 1.0f);
    texCoord << QVector2D(1.0f, 0.0f);
    shader->enableAttributeArray(m_texCoordLocation);
    check_error(f);
    shader->setAttributeArray(m_texCoordLocation, texCoord.constData());
    check_error(f);

    // Render
    glDrawArrays(GL_TRIANGLE_STRIP, 0, vertices.size());
    check_error(f);

    if (m_sendFrame && m_analyseSem.tryAcquire(1)) {
        // Render RGB frame for analysis
        if (!qFuzzyCompare(m_zoom, 1.0f)) {
            // Disable monitor zoom to render frame
            modelView = QMatrix4x4();
            shader->setUniformValue(modelViewLocation, modelView);
        }
        if ((m_fbo == nullptr) || m_fbo->size() != m_profileSize) {
            delete m_fbo;
            QOpenGLFramebufferObjectFormat fmt;
            fmt.setSamples(1);
            m_fbo = new QOpenGLFramebufferObject(m_profileSize.width(), m_profileSize.height(), fmt); // GL_TEXTURE_2D);
        }
        m_fbo->bind();
        glViewport(0, 0, m_profileSize.width(), m_profileSize.height());

        QMatrix4x4 projection2;
        projection2.scale(2.0f / width, 2.0f / height);
        shader->setUniformValue(projectionLocation, projection2);

        glDrawArrays(GL_TRIANGLE_STRIP, 0, vertices.size());
        check_error(f);
        m_fbo->release();
        Q_EMIT analyseFrame(m_fbo->toImage());
        m_sendFrame = false;
    }

    // Cleanup
    shader->disableAttributeArray(m_vertexLocation);
    shader->disableAttributeArray(m_texCoordLocation);
    shader->release();
    for (int i = 0; i < 3; ++i) {
        if (textures[i]) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, 0);
            check_error(f);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    check_error(f);

    quickWindow()->endExternalCommands();
    VideoWidget::renderVideo();
}

void OpenGLVideoWidget::onFrameDisplayed(const SharedFrame &frame)
{
    if (m_isThreadedOpenGL && !m_context) {
        m_context.reset(new QOpenGLContext);
        if (m_context) {
            m_context->setFormat(m_quickContext->format());
            m_context->setShareContext(m_quickContext);
            m_context->create();
        }
    }
    if (m_context && m_context->isValid()) {
        // Using threaded OpenGL to upload textures.
        QOpenGLFunctions *f = m_context->functions();
        m_context->makeCurrent(&m_offscreenSurface);
        uploadTextures(m_context.get(), frame, m_renderTexture, m_nearestNeighborInterpolation);
        f->glBindTexture(GL_TEXTURE_2D, 0);
        check_error(f);
        f->glFinish();
        m_context->doneCurrent();

        m_mutex.lock();
        for (int i = 0; i < 3; ++i)
            std::swap(m_renderTexture[i], m_displayTexture[i]);
        m_mutex.unlock();
    }
#if KDENLIVE_VULKAN_PREVIEW
    m_mutex.lock();
    m_gpuFramePending = true;
    m_mutex.unlock();
    if (m_consumer && !GpuPreview::isActive() && frame.is_valid() && frame.get_image_format() == mlt_image_vulkan) {
        // The GPU preview failed. The consumer only reads its format when it starts
        QMetaObject::invokeMethod(
            this,
            [this]() {
                if (m_consumer && qstrcmp(m_consumer->get("mlt_image_format"), "vulkan") == 0) {
                    restart();
                    startConsumer();
                }
            },
            Qt::QueuedConnection);
    }
#endif
    VideoWidget::onFrameDisplayed(frame);
}

const QStringList OpenGLVideoWidget::getGPUInfo()
{
    if (!m_isInitialized) {
        return {};
    }
    return {QString::fromUtf8((const char *)glGetString(GL_VENDOR)), QString::fromUtf8((const char *)glGetString(GL_RENDERER))};
}
