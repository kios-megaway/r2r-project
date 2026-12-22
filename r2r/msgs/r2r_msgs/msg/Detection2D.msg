# 2D detection box, image coordinate system (top left is original)
float32 x_min         # @r2r.unit px
float32 y_min         # @r2r.unit px
float32 x_max         # @r2r.unit px
float32 y_max         # @r2r.unit px
float32 confidence    # @r2r.range [0, 1]
string label
int32 track_id -1     # -1 = 未跟踪
