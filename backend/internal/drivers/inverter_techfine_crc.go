package drivers

import "fmt"

// crc16XMODEM 计算 CRC-16/XMODEM：多项式 0x1021，初值 0x0000，输入/输出不反转，异或值 0x0000。
func crc16XMODEM(data []byte) uint16 {
	crc := uint16(0)
	for _, b := range data {
		crc ^= uint16(b) << 8
		for i := 0; i < 8; i++ {
			if crc&0x8000 != 0 {
				crc = (crc << 1) ^ 0x1021
			} else {
				crc <<= 1
			}
		}
	}
	return crc
}

// techfineSettingFrame 按「ASCII 负载 + 4 位大写十六进制 CRC + CR」拼一条设置帧。
//
// 协议 V0.5 只给出了 <crc16> 占位和 CRC-16/XMODEM 名称，没有确定 CRC 的线上编码；
// 这里暂按历史编码约定实现，所有写动作都带 protocol_unverified 门禁，
// 取得真机黄金向量后必须先替换/确认本函数，才能解除门禁。
func techfineSettingFrame(payload string) []byte {
	crc := crc16XMODEM([]byte(payload))
	return []byte(fmt.Sprintf("%s%04X", payload, crc))
}
