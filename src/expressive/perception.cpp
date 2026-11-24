#include "pipecat/expressive/perception.hpp"

#include <algorithm>
#include <format>

namespace pipecat::inline PIPECAT_ABI_NAMESPACE {

PerceptionCapabilities PerceptionCapabilities::merge(const PerceptionCapabilities& other) const {
  PerceptionCapabilities out{signals};
  for (auto& term : other.signals) {
    auto it = std::ranges::find_if(out.signals, [&](auto& t) { return t.name == term.name; });
    if (it == out.signals.end()) {
      out.signals.push_back(term);
      continue;
    }
    for (auto& label : term.labels)
      if (std::ranges::find(it->labels, label) == it->labels.end()) it->labels.push_back(label);
    if (it->description.empty()) it->description = term.description;
  }
  return out;
}

std::string format_perception(const std::vector<PerceptionSignal>& signals) {
  std::string out = "(";
  for (size_t i = 0; i < signals.size(); ++i) {
    auto& signal = signals[i];
    if (i) out += ",";
    out += "[" + signal.name + " ";
    if (!signal.labels.empty()) {
      for (size_t j = 0; j < signal.labels.size(); ++j)
        out += std::format("{}{}={:.2f}", j ? ", " : "", signal.labels[j].first, signal.labels[j].second);
    } else {
      out += std::format("value={:g}", signal.value.value_or(0.0));
    }
    out += "]";
  }
  return out + ")";
}

std::vector<PerceptionSignal> merge_perception(const std::optional<std::vector<PerceptionSignal>>& merged,
                                               const std::vector<PerceptionSignal>& reading) {
  std::vector<PerceptionSignal> out = merged.value_or(std::vector<PerceptionSignal>{});
  for (auto& signal : reading) {
    auto it = std::ranges::find_if(out, [&](auto& s) { return s.name == signal.name; });
    if (it == out.end()) {
      out.push_back(signal);
      continue;
    }
    if (!it->labels.empty() || !signal.labels.empty()) {
      auto confidences = it->labels;
      for (auto& [label, confidence] : signal.labels) {
        auto known = std::ranges::find_if(confidences, [&](auto& p) { return p.first == label; });
        if (known == confidences.end()) {
          confidences.emplace_back(label, confidence);
        } else {
          known->second = std::max(known->second, confidence);
        }
      }
      std::ranges::stable_sort(confidences, [](auto& a, auto& b) { return a.second > b.second; });
      *it = PerceptionSignal{signal.name, std::move(confidences), std::nullopt};
    } else {
      std::optional<double> value = it->value;
      if (signal.value && (!value || *signal.value > *value)) value = signal.value;
      *it = PerceptionSignal{signal.name, {}, value};
    }
  }
  return out;
}

}  // namespace pipecat
