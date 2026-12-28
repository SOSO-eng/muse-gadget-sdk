# Zhou V1.0.43 开发存档说明

这是 Zhou 的 Muse Gadget 吧唧（Waveshare ESP32-S3-Touch-AMOLED-1.75C）二次开发存档，
基于上游 facebookincubator/muse-gadget-sdk 提交 1790959。V1.0 定版见 branch `v1.0`；
本分支 `v1.0.43` 为过程开发迭代版（版本规则：过程版 V1.0.x，共识后才升正式 V1.x），
对应 2026-12-26 发布的 V1.0.43 固件源码。

## V1.0.1 – V1.0.43 演进

- V1.0.1–V1.0.5 页面模型：顶部下滑 Launcher（两列卡片）、右滑功能页序列可自定义；
  最终模型 Latest Reply — Home — 功能页序列，两端停、不循环
- V1.0.6–V1.0.8 Poker 牌桌伙伴：Check/Raise/Fold 三按钮情绪反馈、扣下蓄力翻回抽卡、
  圆屏极简布局；灭屏唤醒恢复原页面、底部上滑回首页、唤醒绿块/卡顿修复
- V1.0.9–V1.0.14 TTS 超时与 OTA 内存：合成等待放宽并显示状态；OTA worker 静态预留、
  SS 任务栈移 PSRAM、小分配走 PSRAM（后由 V1.0.16 预算重构根治）
- V1.0.16 内存预算重构：内部 RAM 堆上限约 98KB 的账算清；静态 BSS 111KB→44KB、
  常驻栈移 PSRAM、WithCaps 任务泄漏修复、重连风暴退避、OTA shed 等待对齐
- V1.0.17 离线单词：Check/Raise/Fold 本地 μ-law 音频即时播报，不走网络 TTS；
  快速连点 NVS 同步写 Flash 导致的重启修复（合并延迟保存）
- V1.0.18 语音抢占：单词优先、情绪句空闲后播、按住说话抢占 Poker 音频、单写者音频
- V1.0.19–V1.0.20 计时与崩溃日志：Poker/首页左右时钟、SNTP 对时；48 事件环 +
  panic 上下文落 NVS，Settings > Developer 可查看并上传日志（经自建 relay）
- V1.0.21 OTA 断点续传：Range 续传、进度落 NVS、下载保亮屏保 Wi-Fi 全速
- V1.0.22–V1.0.23 布局与日志：星期英文防乱码、Poker 时钟上移、上传分块发送
- V1.0.24–V1.0.36 用量圆环：首页左上圆环显示账号用量与重置日期（数据经 OTA
  manifest 下发、长按刷新、NVS 缓存）；Keep connected 灭屏保连接滑杆
  （2/5/10/15/30 分钟，默认 2）；Settings 不再闲置自动回首页；圆环灰紫配色
- V1.0.37 语音等待有界化：等待超时自动回 Ready、卡死记录落盘、35 秒自恢复重启、
  硬件看门狗、长按 PWR 约 30 秒强制关机
- V1.0.38 Poker 气氛感知：牌局内本地音量/沉默/节奏特征、六种气氛状态、呼吸点指示、
  爆发与长沉默离线语音；不录音、不转写、不上传，原始音频即弃
- V1.0.39–V1.0.40 网络重连整体审视：唤醒立即重试、BSSID 缓存 TTL、三层退避收敛、
  DHCP 独立期限、SS 半关闭僵尸槽 30 秒回收、连接阶段日志进事件环
- V1.0.41–V1.0.43 服务端 502 韧性：升级 502 时丢弃缓存重解析重拨、首页显示
  Waking Muse、亮屏及唤醒后 3 分钟内 4 秒轮询、502 日志限频汇总保留 Wi-Fi 事件

## 说明

- 无任何密钥/密码/服务器地址写死在源码中；SS、Portal、TTS、OTA 凭据都在设备 NVS 里配置
- 刷机四件套（bootloader/partition-table/ota_data_initial/muse-gadget）不写 NVS，配置保留
- 构建：ESP-IDF v6.0.3，sdkconfig 见 esp32/devices/sdkconfig.muse-cjk-noto
- 24px 字体文件 muse_font_cjk_noto_24.c 因单文件过大拆成 .part00-.part04 存档，
  构建前合并：cat esp32/components/muse/fonts/muse_font_cjk_noto_24.c.part* > esp32/components/muse/fonts/muse_font_cjk_noto_24.c
- esp32/components/muse/avatar/muse_pixel.c 上游 .gitignore 忽略，本存档显式包含
