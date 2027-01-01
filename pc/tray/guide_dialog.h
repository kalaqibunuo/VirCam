#pragma once
#include <string>

namespace vircam {

// Shows the modal "连接助手" dialog (USB debugging, file-transfer mode and ADB driver guidance).
void ShowConnectionGuide(void* instance, const std::string& adbPath);

} // namespace vircam
