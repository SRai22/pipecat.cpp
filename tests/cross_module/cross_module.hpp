// A separately linked shared module, built with hidden visibility, that creates and inspects pipecat
// objects. test_cross_module.cpp checks that RTTI agrees on both sides of the boundary.
#pragma once

#include <string>
#include <typeinfo>
#include <vector>

#include "pipecat/bus/messages.hpp"
#include "pipecat/frames/frames.hpp"

#if defined(_WIN32)
#if defined(PIPECAT_CROSS_MODULE_BUILD)
#define CROSS_MODULE_API __declspec(dllexport)
#else
#define CROSS_MODULE_API __declspec(dllimport)
#endif
#else
#define CROSS_MODULE_API __attribute__((visibility("default")))
#endif

/// One frame of each kind checked: a data frame, a mixin frame, a control frame, a deep subclass.
CROSS_MODULE_API std::vector<pipecat::FramePtr> cross_module_make_frames();

/// The frame and mixin types `frame` casts to, as seen from inside the module, e.g. "Data,Text".
CROSS_MODULE_API std::string cross_module_classify(const pipecat::FramePtr& frame);

CROSS_MODULE_API pipecat::FramePtr cross_module_clone(const pipecat::FramePtr& frame);

CROSS_MODULE_API pipecat::BusMessagePtr cross_module_make_message();

/// The bus message types `message` casts to, as seen from inside the module.
CROSS_MODULE_API std::string cross_module_classify_message(const pipecat::BusMessagePtr& message);

/// The module's type_info for TextFrame; one object process-wide when pipecat is shared and has key functions.
CROSS_MODULE_API const std::type_info& cross_module_text_frame_type();
