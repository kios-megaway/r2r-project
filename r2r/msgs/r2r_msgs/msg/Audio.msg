std_msgs/Header header
uint32 sample_rate    # @r2r.unit Hz
uint8 channels
string format         # @r2r.enum ["pcm_s16le", "pcm_f32le", "opus", "mp3", "wav"]
uint8[] data          # @r2r.blob
