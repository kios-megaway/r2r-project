# N-dimensional, line order. ROS does not have a standard type of frame, VLA/Drival language
string dtype          # @r2r.enum ["bool", "int8", "uint8", "int16", "uint16", "int32", "uint32", "int64", "uint64", "float16", "bfloat16", "float32", "float64"]
uint32[] shape
uint32[] strides      # 字节步长；空 = 紧凑行主序
uint8[] data          # @r2r.blob
