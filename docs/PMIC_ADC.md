# 电池电压：从 vendor_dlkm 得到的真实通道

## 结论

原实现读 `PMIC SID7 + 0x1000 + 0xA0` 的“充电器块 VBAT”是**猜的，且大概率不对**。
`vendor_dlkm.img`（120 MB，ext4）里的模块说明：

- `qti_battery_charger.ko` — 通过 QTI glink/ADSP 取电池信息，不直接读 SPMI；
- `qcom-spmi-adc5-gen3.ko` — 真正直读 SPMI 的 ADC 驱动，字符串里含 `vbat_sns`；
- 没有 `smb5`/`qpnp-charger` 之类模块。

## PM8550B ADC5 Gen3 事实

来自 `dt-bindings/iio/qcom,spmi-adc5-gen3-pm8550b.h`（Samsung SM8650 vendor 内核）：

| 通道 | 虚拟地址 |
|---|---|
| VBAT_SNS_QBG（电量计侧） | `SID 7 << 8 | 0x8F` |
| VBAT_SNS_CHGR（充电器侧） | `SID 7 << 8 | 0x94` |
| VBAT_2S_MID_QBG | `0x96` |
| VBAT_2S_MID_CHGR | `0x9D` |
| VPH_PWR | `0x8E` |

- SPMI SID = 7，ADC SDAM0 = `0x9000`（`vadc@9000`，第二块 TM 在 `0x9100`）
- `vbat_sns_qbg` 的设备树属性：`qcom,pre-scaling = <1 3>`（1/3 分压）
- 换算：`mV = code * 1.875 V * 3 / 4096`（ADC5 Gen3 参考 1.875 V）

## ESP 菜单的 USB 供电检测

菜单通过 PMK8550 的 SDAM0（SID 0，基址 0x9000）读取 PM8550B（SID 7）的 USB_SNS_V_16 通道 0x11。启动判断不访问热监测用的 SDAM1。每次测量丢弃切换通道后的首笔，使用第二笔。旧版电池 DXE 的单次采样和顶栏缓存不参与启动决定。

1. 等待 HS（0x45）就绪且 CONV_REQ（0xE5）归零。若通道 0 的旧结果仍在，先按第 4 步清除。
2. 每笔都重新写入 0x4F 至 0x55 的配置，设置 PERPH_CH 为 0x80，选用立即转换，再向 0xE5 写入 1。与 Android 的电压采样一致，指定绝对校准、1360 抽取、单样本和最短稳定时间。USB_SNS_V_16 使用 1/16 分压和 0x70E4 满量程。
3. 检查 0x46 的故障位和 0x4A 的通道 0 完成位。读回 0x5C 与 0x5D 的小端结果。遇到转换故障，使用 0x4E 应答故障并拒绝本轮数据。
4. 向 0x4B 写入 1，向 0x50 写入 0，再向 0xE5 写入 1。等待请求被处理并确认通道 0 完成位已清零。
5. 确认请求通道空闲后恢复 0x52、0x53、0x55 中本次调整的位。保留其余位，不额外触发转换。未能确认空闲时停止恢复并拒绝当前测量。

握手和清除各限时 15 毫秒，转换各限时 50 毫秒，另计 SPMI 访问时间。菜单遇到超时或异常不使用历史电压。时序依据 [Linux ADC5 Gen3 驱动](https://github.com/torvalds/linux/blob/master/drivers/iio/adc/qcom-spmi-adc5-gen3.c) 和 [寄存器定义](https://github.com/torvalds/linux/blob/master/include/linux/iio/adc/qcom-adc5-gen3-common.h)。

## UEFI 侧实现

- `Library/Tb710fuPmicLib` 新增 SPMI **写**支持：
  - v7 读写通道偏移 `0x1000 * APID`，基址 `PcdSpmiChannelsBase = 0x0C500000`
    （`sm8650.dtsi` 的 `chnls` 段）
  - 写命令 opcode `0xE`，数据写 `WDATA0(0x10)`，状态轮询同 observer
  - 仍只允许写“本 EE 拥有”的 APID
- `Tb710fuBatteryDxe` 改为 ADC5 读取：
  - 先试 `0x94`（充电器侧），失败/全 1 再试 `0x8F`（电量计侧）
  - 原始码 → mV：`code * 1875 * 3 / 4096`
  - CDC“串口诊断”会打印 `0x94/0x8F/0x8E/0x9D` 四个通道的 raw 与换算值
- 旧的 `0x1000 + 0xA0` 读取已删除。

## 仍需实机确认

- ADC APID 是否属于 EE0；若属于 ADSP 的 EE，写配置会返回 `EFI_ACCESS_DENIED`，
  诊断串口会直接显示。
- 电池是 1S 还是 2S：若四个通道换算都落在 5.2 V 以上，说明是 2S，需要改分压/量程假设。
- 充电状态寄存器仍未定位；`qti_battery_charger` 走 glink，UEFI 预启动拿不到。
