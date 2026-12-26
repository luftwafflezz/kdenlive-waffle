/*
    SPDX-FileCopyrightText: 2026 KdenLive-waffle contributors
    SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
*/

#pragma once

#include <QString>

/** @brief State of the Vulkan preview for this session.
 *
 * When it is on, MLT decodes and scales on a Vulkan device that its placebo module owns, the monitors ask
 * their consumer for Vulkan frames, and VulkanFrameImporter brings those into Qt Quick's OpenGL context.
 *
 * It is Linux only for now. Elsewhere, and whenever something it needs is missing, init() leaves it off and
 * the monitors keep using CPU frames.
 */
namespace GpuPreview {

/** @brief True if the user asked for it, in the settings or with KDENLIVE_WAFFLE_GPU=1 (or =0 to force it off). */
bool isRequested();

/** @brief Create the Vulkan device. Call this once, on the GUI thread, after the MLT repository is loaded and
 *  before the first producer is created: MLT only attaches its GPU filters to producers created later. */
void init();

/** @brief True while monitors should ask for Vulkan frames. Can be called from any thread. */
bool isActive();

/** @brief Go back to CPU frames until the next start, and log why. Can be called from any thread. */
void disable(const QString &reason);

} // namespace GpuPreview
