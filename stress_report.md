# epass fuzz 报告

生成: 2026-08-01 19:02:53
用例总数: 23  卡死(WEDGE): 0

## quick

- **OK** `zero_byte_file` 0 字节文件 put/stat/get 一致
- **OK** `rapid_hello_300` 1563 ops/s, 最差单次 4ms

## bandwidth

- **OK** `put_4MB_chunk16K` 0.63 MB/s, 单帧最大往返 0.1s
- **OK** `get_ranged_2MB_seg` 0.79 MB/s, md5 一致, 最大往返 2.6s
- **OK** `get_singleframe_4MB` 0.79 MB/s, md5 一致

## bigfile

- **OK** `put_24MB_verify_md5` 0.62 MB/s, 设备侧 md5 一致
- **OK** `get_back_4MB_seg` 0.78 MB/s, md5 一致

## frames

- **OK** `put_chunk=1` 帧总长 29B
- **OK** `put_chunk=36` 帧总长 64B (64 整数倍)
- **OK** `put_chunk=63` 帧总长 91B
- **OK** `put_chunk=64` 帧总长 92B
- **OK** `put_chunk=65` 帧总长 93B
- **OK** `put_chunk=100` 帧总长 128B (64 整数倍)
- **OK** `put_chunk=4096` 帧总长 4124B
- **OK** `put_chunk=16356` 帧总长 16384B (64 整数倍)
- **OK** `put_chunk=16380` 帧总长 16408B
- **OK** `put_chunk=16384` 帧总长 16412B
- **OK** `get_length=8MB_on_1KB_file` length 超文件长被截断为实际大小
- **OK** `put_single_chunk_1MB` 1MB 单帧整收整存, 回读一致

## soak

- **OK** `putgetrm_x25_rss` RssAnon 1428KB -> 1428KB (Δ+0KB)

## sessions

- **OK** `dangling_begin_x20` 成功 16 个后开始拒绝(4 个 ERROR)，未卡死
- **MISMATCH** `recover_then_put` ERROR: begin upload failed: no free upload session

## enospc

- **ERR** `fill_nand` nand_free=229764096B 不适合此测试，跳过
