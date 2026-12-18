# Zhou V1.0 存档说明

这是 Zhou 的 Muse Gadget 吧唧（Waveshare ESP32-S3-Touch-AMOLED-1.75C）二次开发存档，
基于上游 facebookincubator/muse-gadget-sdk 的提交 1790959，开发于 2026-12-16 至 12-18。
固件内部版本演进到 zhou-v18，本存档对应 v18 的全部源码改动。

## 功能清单

- 中文显示：Noto Sans SC 24px 中文字体，实时字幕与 Latest Reply 均可读
- 像素皮卡丘头像：64x64 程序化渲染，含 idle/listening/thinking/speaking 等动画状态
- 推图：display.draw_file 推送 JPEG 到吧唧屏幕
- 语音回复（TTS）：自建 relay（edge-tts）流式合成，Settings 里可开关，音量可调
- 在线升级（OTA）：Settings > About > Check for update，清单 SHA-256 校验，失败不切槽、连不上自动回滚；升级前自动暂停 Portal 并释放连接
- 内置 Shadowsocks 客户端：AEAD 四种 + legacy 九种（含 aes-256-cfb），Settings 里表单配置、测连接
- 公司网 Portal 自动登录：直连探测、通用表单解析、Ruijie ePortal 适配（从登录页 JS 提取真实接口），凭据只存设备 NVS，认证被拒立即停重试防锁号
- Wi-Fi 快捷切换：单击已保存网络直接切换，长按进详情（改密码/代理/忘掉）
- 胶囊 Settings UI：深紫圆角胶囊行、状态值右对齐、BACK/OK 按钮，行高与圆屏协调
- 显示流畅度：QSPI 40→80MHz、TE 相位对齐，头像动画约 30fps

## 说明

- 无任何密钥/密码写死在源码中；SS、Portal、TTS 的凭据都在设备 NVS 里配置
- 刷机四件套（bootloader/partition-table/ota_data_initial/muse-gadget）不写 NVS，配置保留
- 构建：ESP-IDF v6.0.3，sdkconfig 见 esp32/devices/sdkconfig.muse-cjk-noto
- 24px 字体文件 muse_font_cjk_noto_24.c 因单文件过大拆成 .part00-.part04 存档，
  构建前合并：cat esp32/components/muse/fonts/muse_font_cjk_noto_24.c.part* > esp32/components/muse/fonts/muse_font_cjk_noto_24.c
