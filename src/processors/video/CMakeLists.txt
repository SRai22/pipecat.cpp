# Needs OpenCV (cv::VideoCapture).
if(PIPECAT_WITH_OPENCV)
  target_sources(pipecat PRIVATE video_capture_processor.cpp)
endif()
