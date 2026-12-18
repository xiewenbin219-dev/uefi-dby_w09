//
// Copyright (c) 2026 DBY-W09 WoA contributors. All Rights Reserved.
// SPDX-License-Identifier: MIT
//

DefinitionBlock ("SSDT.aml", "SSDT", 2, "DBY   ", "SDC2", 1)
{
    Scope (\_SB)
    {
        //
        // DBY-W09 microSD (SDCC2 / sdhci-msm-v5).
        //
        // 数值来自真机 DTB（2026-12-05 解包 + 交叉验证）：
        //   /soc/sdhci@8804000: reg = <0x08804000 0x1000>
        //   interrupts = <0 0xcc 4  0 0xde 4>   -> hc_irq=204, pwr_irq=222
        //   qcom,bus-width = <4>, cd-gpios = GPIO77
        //
        // Windows 侧由 inbox sdport.sys / sdbus.sys / sdstor.sys 接手 (PNP0D40)；
        // _CID 保留 QCOM2466 给高通 OEM 驱动留后路。
        //
        Device (SDC2)
        {
            Name (_HID, "PNP0D40")
            Name (_CID, "QCOM2466")
            Name (_UID, 1)
            Name (_CCA, 0)

            Method (_RMV, 0, NotSerialized)
            {
                Return (1)
            }

            Method (_STA, 0, NotSerialized)
            {
                Return (0x0F)
            }

            Method (_CRS, 0, Serialized)
            {
                Name (RBUF, ResourceTemplate ()
                {
                    Memory32Fixed (ReadWrite, 0x08804000, 0x00001000)
                    Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive, , , ) { 204 }
                })
                Return (RBUF)
            }
        }
    }
}
