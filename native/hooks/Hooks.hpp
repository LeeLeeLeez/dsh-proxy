// DSH-Proxy - 钩子对外接口
#pragma once

namespace Hooks {

// 安装网络 + 进程创建钩子；配置不可用时返回 false（进程保持 BYPASS）
bool Install();

void Uninstall();

// 仅注入子进程、不做本进程网络代理（留给后续“只代理特定进程角色”的扩展）
void SetNetworkEnabled(bool enabled);

}  // namespace Hooks
