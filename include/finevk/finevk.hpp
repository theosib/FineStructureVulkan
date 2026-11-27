#pragma once

// FineStructure Vulkan - Main include file
// Include this header to access all of finevk-core

// Core foundation (Layer 1)
#include "finevk/core/logging.hpp"
#include "finevk/core/instance.hpp"
#include "finevk/core/surface.hpp"
#include "finevk/core/debug.hpp"

// Window Management
#include "finevk/window/window.hpp"

// Device & Memory Management (Layer 2)
#include "finevk/device/physical_device.hpp"
#include "finevk/device/logical_device.hpp"
#include "finevk/device/memory.hpp"
#include "finevk/device/buffer.hpp"
#include "finevk/device/buffer_pool.hpp"
#include "finevk/device/staging_pool.hpp"
#include "finevk/device/upload_batch.hpp"
#include "finevk/device/image.hpp"
#include "finevk/device/sampler.hpp"
#include "finevk/device/command.hpp"

// Rendering Infrastructure (Layer 3)
#include "finevk/rendering/swapchain.hpp"
#include "finevk/rendering/renderpass.hpp"
#include "finevk/rendering/framebuffer.hpp"
#include "finevk/rendering/pipeline.hpp"
#include "finevk/rendering/sync.hpp"
#include "finevk/rendering/descriptors.hpp"
#include "finevk/rendering/render_target.hpp"
#include "finevk/rendering/render_surface.hpp"
#include "finevk/rendering/offscreen_surface.hpp"

// High-Level Abstractions (Layer 4)
#include "finevk/high/texture.hpp"
#include "finevk/high/mesh.hpp"
#include "finevk/high/raw_mesh.hpp"
#include "finevk/high/uniform_buffer.hpp"
#include "finevk/high/format_utils.hpp"
#include "finevk/high/simple_renderer.hpp"
#include "finevk/high/material.hpp"

// Engine Features (Layer 5)
#include "finevk/engine/asset_loader.hpp"
#include "finevk/engine/camera.hpp"
#include "finevk/engine/render_agent.hpp"
#include "finevk/engine/frame_clock.hpp"
#include "finevk/engine/game_loop.hpp"
#include "finevk/engine/deferred_disposer.hpp"
#include "finevk/engine/input_manager.hpp"

// Forward declarations and common types
#include "finevk/core/types.hpp"
