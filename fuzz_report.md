# epass fuzz 报告

生成: 2026-08-01 13:59:11
用例总数: 34  卡死(WEDGE): 1

## h1_malformed

- **OK** `bad_magic` 24B 头，magic=0xDEADBEEF
- **OK** `bad_version` version=0x9999
- **OK** `bad_crc` 合法头+payload，CRC 故意错
- **OK** `unknown_type` type=0x7777 CRC 正确
- **OK** `oversized_plen` plen=0xFFFFFFFF 只发头

## h2_out_zlp

- **OK** `total=256_with_zlp` 64 整数倍帧+正确 ZLP
- **WEDGE** `total=192_no_zlp` 64 整数倍帧但缺 ZLP | SET_INTERFACE 恢复成功
- **OK** `total=133_extra_zlp` 非整数倍帧+多余 ZLP

## h3_in_boundary

- **MISMATCH** `get_len=0` payload 不符: got 40000B want 0B
- **OK** `get_len=1` 回帧 25B CRC 校验通过
- **OK** `get_len=40` 回帧 64B CRC 校验通过
- **OK** `get_len=63` 回帧 87B CRC 校验通过
- **OK** `get_len=64` 回帧 88B CRC 校验通过
- **OK** `get_len=65` 回帧 89B CRC 校验通过
- **OK** `get_len=127` 回帧 151B CRC 校验通过
- **OK** `get_len=128` 回帧 152B CRC 校验通过
- **OK** `get_len=129` 回帧 153B CRC 校验通过
- **OK** `get_len=191` 回帧 215B CRC 校验通过
- **OK** `get_len=192` 回帧 216B CRC 校验通过
- **OK** `get_len=193` 回帧 217B CRC 校验通过
- **OK** `get_len=511` 回帧 535B CRC 校验通过
- **OK** `get_len=512` 回帧 536B CRC 校验通过
- **OK** `get_len=513` 回帧 537B CRC 校验通过
- **OK** `get_len=16360` 回帧 16384B CRC 校验通过
- **OK** `get_len=16384` 回帧 16408B CRC 校验通过
- **OK** `get_len=16408` 回帧 16432B CRC 校验通过
- **OK** `get_len=16416` 回帧 16440B CRC 校验通过
- **OK** `get_len=32768` 回帧 32792B CRC 校验通过
- **OK** `get_len=39999` 回帧 40023B CRC 校验通过
- **OK** `get_len=40000` 回帧 40024B CRC 校验通过

## h4_resync

- **OK** `split_header_then_complete` 24B 头拆成 12+12
- **OK** `garbage_then_valid_frame` 32B 垃圾 + 合法 HELLO
- **OK** `byte_by_byte` 逐字节写一整帧
- **OK** `abort_then_reconnect` 半帧后重开设备再发合法帧
