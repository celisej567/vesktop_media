#include <cuda_runtime.h>

__device__ float luma(uchar4 rgb)
{
    return 0.182586f * rgb.x + 0.614231f * rgb.y + 0.062007f * rgb.z + 16.f;
}

extern "C" __global__ void convert(cudaTextureObject_t image, unsigned char* yPlane, unsigned char* uvPlane,
                                   int yPitch, int uvPitch, int width, int height, float scaleX, float scaleY)
{
    int x = 2 * (blockIdx.x * blockDim.x + threadIdx.x);
    int y = 2 * (blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= width || y >= height) return;
    float r = 0, g = 0, b = 0;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx) {
            uchar4 pixel = tex2D<uchar4>(image, (x + dx + .5f) * scaleX, (y + dy + .5f) * scaleY);
            yPlane[(y + dy) * yPitch + x + dx] = __float2uint_rn(luma(pixel));
            r += pixel.x * .25f; g += pixel.y * .25f; b += pixel.z * .25f;
        }
    uvPlane[y / 2 * uvPitch + x] = __float2uint_rn(128.f - .100644f * r - .338572f * g + .439216f * b);
    uvPlane[y / 2 * uvPitch + x + 1] = __float2uint_rn(128.f + .439216f * r - .398942f * g - .040274f * b);
}
