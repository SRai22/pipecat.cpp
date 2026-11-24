target_sources(pipecat PRIVATE
  speculation_gate.cpp
  classifier_turn_stop.cpp
  wake_phrase_turn_start.cpp
  user_turn_completion.cpp
  llm_turn_completion.cpp
  wait_reassurance.cpp
  user_mute.cpp
  user_idle_controller.cpp
  user_turn_controller.cpp
  user_turn_strategies.cpp
)
