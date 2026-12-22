#pragma once
#include <cstddef>
// A mock of an external model SDK: the public interface deliberately contains
// no R2R types. Replace this library/target with a real vendor SDK later.
extern "C" {
struct MockModel;
struct MockDetection { int class_id; double score; double x, y, width, height; };
MockModel* mock_model_open(const char* model_id, unsigned seed);
void mock_model_close(MockModel* model);
// Negative means failure; otherwise the number of detections written to output.
int mock_model_infer(MockModel* model, const unsigned char* bytes, std::size_t size,
                     double threshold, MockDetection* output, std::size_t capacity);
const char* mock_engine_version();
double mock_score(unsigned fingerprint, unsigned object_index);
}
