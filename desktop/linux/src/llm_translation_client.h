#pragma once

#include "app_config.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace voicestick {

class LLMTranslationClient {
public:
    explicit LLMTranslationClient(AppConfig config);

    void Transform(std::string text,
                   OutputProfile profile,
                   std::vector<std::string> hotwords,
                   std::function<void(bool, std::string)> completion) const;

    void Translate(std::string text,
                   std::string target_language,
                   std::vector<std::string> hotwords,
                   std::function<void(bool, std::string)> completion) const;

    // The chat completions request body that Transform sends.
    std::string RequestBody(const std::string& text,
                            const OutputProfile& profile,
                            const std::vector<std::string>& hotwords) const;

private:
    std::string TransformSync(const std::string& text,
                              const OutputProfile& profile,
                              const std::vector<std::string>& hotwords,
                              std::string* error) const;
    static std::string ChatCompletionsUrl(const std::string& base_url, std::string* error);
    static std::string SystemPrompt(const OutputProfile& profile,
                                    const std::vector<std::string>& hotwords);

    AppConfig config_;
};

} // namespace voicestick
