/*
 * Copyright 2022 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// #define LOG_NDEBUG 0
#undef LOG_TAG
#define LOG_TAG "SurfaceFlinger"
#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include <common/trace.h>
#include <gui/GLConsumer.h>
#include <math/vec3.h>
#include <system/window.h>

#include <utils/Log.h>
#include <renderengine/impl/ExternalTexture.h>
#include <ui/GraphicBuffer.h>
#include <gralloctypes/Gralloc4.h>
#include <cutils/properties.h>

//RK code: Use im2d api for NV15 conversion
#include <im2d.hpp>
//RK code: Use rkx api for NV15 conversion
#include <dlfcn.h>


#include "LayerFE.h"
#include "SurfaceFlinger.h"
#include "ui/FenceResult.h"

namespace android {

namespace {

struct RKClientCompositeColorProperties {
    bool inited = false;
    bool bypassSDR2020 = true;
    bool disableHDR = false;
    void init() {
        if (!inited) {
            int hdr_force_disable =
                    property_get_int32("debug.sf.hdr_force_disable", 0) > 0;
            int hdr_force_overlay =
                    property_get_int32("sys.hwc.hdr_video_force_overlay", 0) > 0;

            // Disable HDR if hdr_force_disable is set or HDR force overlay is enabled
            disableHDR = hdr_force_disable || hdr_force_overlay;

            bypassSDR2020 = property_get_int32("debug.sf.bypass_bt2020_sdr", 1) > 0;

            inited = true;
        }
    }

public:
    int GetBypassSDR2020() {
        init();
        return bypassSDR2020;
    }
    int GetDisableHDR() {
        init();
        return disableHDR;
    }
} RKClientCompositeColorProperties_;

constexpr float defaultMaxLuminance = 1000.0;

constexpr mat4 inverseOrientation(uint32_t transform) {
    const mat4 flipH(-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1);
    const mat4 flipV(1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1);
    const mat4 rot90(0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 1);
    mat4 tr;

    if (transform & NATIVE_WINDOW_TRANSFORM_ROT_90) {
        tr = tr * rot90;
    }
    if (transform & NATIVE_WINDOW_TRANSFORM_FLIP_H) {
        tr = tr * flipH;
    }
    if (transform & NATIVE_WINDOW_TRANSFORM_FLIP_V) {
        tr = tr * flipV;
    }
    return inverse(tr);
}

FloatRect reduce(const FloatRect& win, const Region& exclude) {
    if (CC_LIKELY(exclude.isEmpty())) {
        return win;
    }
    // Convert through Rect (by rounding) for lack of FloatRegion
    return Region(Rect{win}).subtract(exclude).getBounds().toFloatRect();
}

// Computes the transform matrix using the setFilteringEnabled to determine whether the
// transform matrix should be computed for use with bilinear filtering.
void getDrawingTransformMatrix(const std::shared_ptr<renderengine::ExternalTexture>& buffer,
                               Rect bufferCrop, uint32_t bufferTransform, bool filteringEnabled,
                               float outMatrix[16]) {
    if (!buffer) {
        ALOGE("Buffer should not be null!");
        return;
    }
    GLConsumer::computeTransformMatrix(outMatrix, static_cast<float>(buffer->getWidth()),
                                       static_cast<float>(buffer->getHeight()),
                                       buffer->getPixelFormat(), bufferCrop, bufferTransform,
                                       filteringEnabled);
}

} // namespace

LayerFE::LayerFE(const std::string& name) : mName(name) {}

LayerFE::~LayerFE() {
    // Ensures that no promise is left unfulfilled before the LayerFE is destroyed.
    // An unfulfilled promise could occur when a screenshot is attempted, but the
    // render area is invalid and there is no memory for the capture result.
    if (mReleaseFencePromiseStatus == ReleaseFencePromiseStatus::INITIALIZED) {
        setReleaseFence(Fence::NO_FENCE);
    }
}

const compositionengine::LayerFECompositionState* LayerFE::getCompositionState() const {
    return mSnapshot.get();
}

bool LayerFE::onPreComposition(bool) {
    return mSnapshot->hasReadyFrame;
}

static RK_SfFeatureFlags mRKSfFeatureFlags;
struct Rk_Nv15CvtFunctions{
  public:
    static const int HAL_PIXEL_FORMAT_YCrCb_NV12_ = 0x15;
    static const int HAL_PIXEL_FORMAT_YCrCb_NV12_10_ = 0x17;
    static const int MAX_DST_BUFFER_NUM_=2;
    static constexpr const char RK_XXX_PATH_P010_[] = "/system/lib64/librockchipxxx.so";
    static constexpr const char RK_XXX_PATH_NV12_[] = "/system/lib/librockchipxxx.so";

    template <typename T>
    inline static T ALIGN(T value, T base) {
        return (((value) + ((base)-1)) & ~((base)-1));
    }
    template <typename T>
    inline static T ALIGN_DOWN(T value, T base) {
        return (value & (~(base - 1)));
    }

    const sp<GraphicBuffer> & compatible_rk_nv12_10_format(const sp<GraphicBuffer>& srcBuffer, const Rect& rect) {
        if(!bInit_){
            Init();
        }

        if(cvtFunc == RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_NV12_BY_RGA){
            return rgaCopyBit(srcBuffer,rect);
        }
        
        int yuvIndex ;
        yuvcnt ++;
        yuvIndex = yuvcnt % MAX_DST_BUFFER_NUM_;

        uint32_t src_w = srcBuffer->getWidth();
        uint32_t src_stride = 0;
        uint32_t src_hstride = 0;
        auto& mapper = GraphicBufferMapper::get();
        std::vector<ui::PlaneLayout> plane_layouts;
        mapper.getPlaneLayouts(srcBuffer->handle, &plane_layouts);
        for (const auto&plane_layout : plane_layouts) {
            for (const auto& plane_layout_component : plane_layout.components) {
                auto type = static_cast<aidl::android::hardware::graphics::common::PlaneLayoutComponentType>
                                                                        (plane_layout_component.type.value);
                if(type == aidl::android::hardware::graphics::common::PlaneLayoutComponentType::Y){
                    src_stride = static_cast<uint32_t>(plane_layout.strideInBytes);
                    break;
                }
            }
        }
        src_hstride = static_cast<uint32_t>(plane_layouts[0].heightInSamples);

        uint32_t src_w_align = 0;
        if (src_stride < (uint32_t)(ALIGN((int)src_w, REQUIRE_ALIGN) * 1.25)) {
            uint32_t w_tmp = static_cast<uint32_t>(floor(static_cast<float>(src_stride) / 1.25));
            src_w_align = (uint32_t)ALIGN_DOWN((int)w_tmp, REQUIRE_ALIGN);
            ALOGW("nv12_10 Warning[%s,%d]: src_w=%d align_w=%d src_stride=%d!\n",
                    __FUNCTION__,__LINE__, src_w, src_w_align, src_stride);
        } else {
            src_w_align = (uint32_t)ALIGN((int)src_w, REQUIRE_ALIGN);
        }

        if ((dstBufferCache[yuvIndex] != NULL) &&
            (dstBufferCache[yuvIndex]->getWidth() != src_w_align ||
            dstBufferCache[yuvIndex]->getHeight() != src_hstride)) {
            dstBufferCache[yuvIndex] = NULL;
        }
        if (dstBufferCache[yuvIndex] == NULL) {
            dstBufferCache[yuvIndex] = sp<GraphicBuffer>::make(src_w_align, src_hstride, dstBufferFormat, dstBufferUsage);
            ALOGV("nv12_10[%s,%d]: src[w=%d,h=%d,ws=%d,hs=%d] dst:[w=%d,h=%d,f=0x%x,u:0x%" PRIx32"]\n",
                                                        __FUNCTION__,__LINE__,
                                                        src_w, srcBuffer->getHeight(),
                                                        src_stride, src_hstride,
                                                        dstBufferCache[yuvIndex]->getWidth(),
                                                        dstBufferCache[yuvIndex]->getHeight(),
                                                        dstBufferFormat, dstBufferUsage);
        }

        void *src_vaddr;
        void *dst_vaddr;
        srcBuffer->lock(GRALLOC_USAGE_SW_READ_OFTEN, &src_vaddr);
        dstBufferCache[yuvIndex]->lock(GRALLOC_USAGE_SW_WRITE_OFTEN|GRALLOC_USAGE_SW_READ_OFTEN, &dst_vaddr);

        if(cvtFunc == RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_P010_BY_NEON){
            memcpy_to_p010(src_vaddr, dst_vaddr, (int)src_w_align, (int)src_hstride, (int)src_stride);
        }else if(cvtFunc == RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_NV12_BY_NEON){
            memcpy_to_NV12(src_vaddr, dst_vaddr, (int)src_w_align, (int)src_hstride, (int)src_stride);
        }

        srcBuffer->unlock();
        dstBufferCache[yuvIndex]->unlock();

        return dstBufferCache[yuvIndex];
    }

  private:

    typedef void (*__rockchipxxx)(uint8_t *src, uint8_t *dst, int w, int h, int srcStride, int dstStride, int area);

    int yuvcnt = 0;//for buffer counting
    sp<GraphicBuffer> dstBufferCache[MAX_DST_BUFFER_NUM_];
    bool bInit_ = false;

    //Runtime informations
    uint32_t dstBufferUsage = GraphicBuffer::USAGE_HW_TEXTURE;
    int dstBufferFormat = HAL_PIXEL_FORMAT_YCrCb_NV12_;
    int REQUIRE_ALIGN = 16;
    RK_SfFeatureFlags::RkNv15CvtFunc cvtFunc = RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_NV12_BY_RGA;

    void Init(){
        cvtFunc = mRKSfFeatureFlags.Nv15CvtFunc();
        switch (cvtFunc)
        {
        case RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_NV12_BY_RGA:
            dstBufferUsage = GraphicBuffer::USAGE_HW_TEXTURE;
            dstBufferFormat = HAL_PIXEL_FORMAT_YCrCb_NV12_;
            REQUIRE_ALIGN = 16;
            break;
        case RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_P010_BY_NEON:
            dstBufferUsage = GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_READ_OFTEN | GraphicBuffer::USAGE_SW_WRITE_OFTEN;
            dstBufferFormat = HAL_PIXEL_FORMAT_YCBCR_P010;
            REQUIRE_ALIGN = 64;
            break;
        case RK_SfFeatureFlags::RkNv15CvtFunc::RK_NV15_TO_NV12_BY_NEON:
            dstBufferUsage = GraphicBuffer::USAGE_HW_TEXTURE | GraphicBuffer::USAGE_SW_READ_OFTEN | GraphicBuffer::USAGE_SW_WRITE_OFTEN;
            dstBufferFormat = HAL_PIXEL_FORMAT_YCrCb_NV12_;
            REQUIRE_ALIGN = 32;
            break;
        default:
            dstBufferUsage = GraphicBuffer::USAGE_HW_TEXTURE;
            dstBufferFormat = HAL_PIXEL_FORMAT_YCrCb_NV12_;
            REQUIRE_ALIGN = 16;
            break;
        }
        bInit_ = true;
    }

    const sp<GraphicBuffer> & rgaCopyBit(sp<GraphicBuffer> src_buf, const Rect& rect){

        int ret = 0;
        rga_buffer_t src;
        rga_buffer_t dst;
        rga_buffer_t pat;
        im_rect src_rect;
        im_rect dst_rect;
        im_rect pat_rect;

        memset(&src, 0, sizeof(rga_buffer_t));
        memset(&dst, 0, sizeof(rga_buffer_t));
        memset(&pat, 0, sizeof(rga_buffer_t));
        memset(&src_rect, 0, sizeof(im_rect));
        memset(&dst_rect, 0, sizeof(im_rect));
        memset(&pat_rect, 0, sizeof(im_rect));

        dst_rect.x = src_rect.x = rect.left;
        dst_rect.y = src_rect.y = rect.top;
        dst_rect.width  = src_rect.width  = rect.right - rect.left;
        dst_rect.height = src_rect.height = rect.bottom -  rect.top;

        uint32_t src_w = src_buf->getWidth();
        uint32_t src_stride = 0;
        uint32_t src_hstride = 0;
        auto& mapper = GraphicBufferMapper::get();
        std::vector<ui::PlaneLayout> plane_layouts;
        mapper.getPlaneLayouts(src_buf->handle, &plane_layouts);
        for (const auto&plane_layout : plane_layouts) {
            for (const auto& plane_layout_component : plane_layout.components) {
                auto type = static_cast<aidl::android::hardware::graphics::common::PlaneLayoutComponentType>
                                                                        (plane_layout_component.type.value);
                if(type == aidl::android::hardware::graphics::common::PlaneLayoutComponentType::Y){
                    src_stride = static_cast<uint32_t>(plane_layout.strideInBytes);
                    break;
                }
            }
        }
        src_hstride = static_cast<uint32_t>(plane_layouts[0].heightInSamples);

        uint32_t src_w_align = 0;
        if (src_stride < (uint32_t)(ALIGN((int)src_w, REQUIRE_ALIGN) * 1.25)) {
            uint32_t w_tmp = static_cast<uint32_t>(floor(static_cast<float>(src_stride) / 1.25));
            src_w_align = (uint32_t)ALIGN_DOWN((int)w_tmp, REQUIRE_ALIGN);
            ALOGW("nv12_10 Warning[%s,%d]: src_w=%d align_w=%d src_stride=%d!\n",
                    __FUNCTION__,__LINE__, src_w, src_w_align, src_stride);
        } else {
            src_w_align = (uint32_t)ALIGN((int)src_w, REQUIRE_ALIGN);
        }

        int yuvIndex = 0;
        yuvcnt ++;
        yuvIndex = yuvcnt % MAX_DST_BUFFER_NUM_;
        if((dstBufferCache[yuvIndex] != NULL) &&
            (src_w_align != dstBufferCache[yuvIndex]->getWidth() ||
            src_hstride != dstBufferCache[yuvIndex]->getHeight())){
            dstBufferCache[yuvIndex] = NULL;
        }
        if(dstBufferCache[yuvIndex] == NULL){
            ALOGV("nv12_10[%s,%d]: src[w=%d,h=%d,ws=%d,hs=%d] dst:[w=%d,h=%d,f=0x%x,u:0x%" PRIx32"]\n",
                                                        __FUNCTION__,__LINE__,
                                                        src_w, src_buf->getHeight(),
                                                        src_stride, src_hstride,
                                                        dstBufferCache[yuvIndex]->getWidth(),
                                                        dstBufferCache[yuvIndex]->getHeight(),
                                                        dstBufferFormat, dstBufferUsage);
            dstBufferCache[yuvIndex] = sp<GraphicBuffer>::make(src_w_align, src_hstride, dstBufferFormat, dstBufferUsage);
        }

        src = wrapbuffer_GraphicBuffer(src_buf);
        src.wstride = (int)src_stride;
        src.hstride = (int)src_hstride;
        dst = wrapbuffer_GraphicBuffer(dstBufferCache[yuvIndex]);
        dst.wstride = (int)src_w_align;
        dst.hstride = (int)src_hstride;

        ret = improcess(src, dst, pat, src_rect, dst_rect, pat_rect, 0);
        if (ret != IM_STATUS_SUCCESS) {
            ALOGE("nv12_10: RGA run fail! yuvIndex=%d src[x=%d,y=%d,w=%d,h=%d,ws=%d,hs=%d,format=0x%x], "
                                    "dst[x=%d,y=%d,w=%d,h=%d,ws=%d,hs=%d,format=0x%x]\n",
                                    yuvIndex, src_rect.x, src_rect.y, src_rect.width, src_rect.height,
                                    src.wstride, src.hstride, src_buf->getPixelFormat(),
                                    dst_rect.x, dst_rect.y, dst_rect.width, dst_rect.height,
                                    dst.wstride, dst.hstride, dstBufferCache[yuvIndex]->getPixelFormat());
            ALOGE("nv12_10: RGA running failed, %s\n", imStrError((IM_STATUS)ret));
        }

        return dstBufferCache[yuvIndex];
    }

    void memcpy_to_p010(void * src_vaddr, void *dst_vaddr, int w, int h, int src_stride) {
        static void* dso = NULL;
        static __rockchipxxx rockchipxxx = NULL;

        if (dso == NULL) {
            dso = dlopen(RK_XXX_PATH_P010_, RTLD_NOW | RTLD_LOCAL);
        }
        if (dso == 0) {
            ALOGE("nv12_10: can't not find %s ! error=%s \n",RK_XXX_PATH_P010_,dlerror());
            return ;
        }

        if (rockchipxxx == NULL) {
            rockchipxxx = (__rockchipxxx)dlsym(dso, "_Z11rockchipxxxPhS_iiiii");
        }
        if (rockchipxxx == NULL) {
            ALOGE("nv12_10: can't not find target function in %s ! \n",RK_XXX_PATH_P010_);
            dlclose(dso);
            return ;
        }

        rockchipxxx((uint8_t*)src_vaddr, (uint8_t*)dst_vaddr, w, h, src_stride, w * 2, 0);
    }

    void memcpy_to_NV12(void * src_vaddr, void *dst_vaddr, int w, int h, int src_stride) {

        static void* dso = NULL;
        static __rockchipxxx rockchipxxx = NULL;
        if (dso == NULL)
            dso = dlopen(RK_XXX_PATH_NV12_, RTLD_NOW | RTLD_LOCAL);
        if (dso == 0) {
            ALOGE("nv12_10: can't not find %s ! error=%s \n",RK_XXX_PATH_NV12_,dlerror());
            return ;
        }

        if (rockchipxxx == NULL)
            rockchipxxx = (__rockchipxxx)dlsym(dso, "_Z15rockchipxxx3288PhS_iiiii");
        if (rockchipxxx == NULL) {
            ALOGE("nv12_10: can't not find target function in %s ! \n",RK_XXX_PATH_NV12_);
            dlclose(dso);
            return ;
        }

        rockchipxxx((uint8_t*)src_vaddr, (uint8_t*)dst_vaddr, w, h, src_stride, w, 0);
    }

}mRkNv15CvtFunctions_;

struct Rk_RfbcCvtFunctions{
  public:

    static bool IsRfbcFormat(int halFormat) {
        switch (halFormat) {
            case HAL_PIXEL_FORMAT_YUV420_8BIT_RFBC:
            case HAL_PIXEL_FORMAT_YUV422_8BIT_RFBC:
            case HAL_PIXEL_FORMAT_YUV444_8BIT_RFBC:
            case HAL_PIXEL_FORMAT_YUV420_10BIT_RFBC:
            case HAL_PIXEL_FORMAT_YUV422_10BIT_RFBC:
                // case HAL_PIXEL_FORMAT_YUV444_10BIT_RFBC: //Not supported by RGA yet
                return true;
            default:
                return false;
        }
    }

    static int HalRfbcToRgaFormat(int halFormat) {
        switch (halFormat) {
            case HAL_PIXEL_FORMAT_YUV420_8BIT_RFBC:
                return RK_FORMAT_YCbCr_420_SP;
            case HAL_PIXEL_FORMAT_YUV422_8BIT_RFBC:
                return RK_FORMAT_YCbCr_422_SP;
            case HAL_PIXEL_FORMAT_YUV444_8BIT_RFBC:
                return RK_FORMAT_YCbCr_444_SP;
            case HAL_PIXEL_FORMAT_YUV420_10BIT_RFBC:
                return RK_FORMAT_YCbCr_420_SP_10B;
            case HAL_PIXEL_FORMAT_YUV422_10BIT_RFBC:
                return RK_FORMAT_YCbCr_422_SP_10B;
            // case HAL_PIXEL_FORMAT_YUV444_10BIT_RFBC:
            default:
                return halFormat;
        }
        return halFormat;
    }

    const sp<GraphicBuffer>& ConvertRfbcByRga(sp<GraphicBuffer> src_buf, const Rect& rect, int src_width, int src_height)
    {
        int ret = 0;
        rga_buffer_t src;
        rga_buffer_t dst;
        rga_buffer_t pat;
        im_rect src_rect;
        im_rect dst_rect;
        im_rect pat_rect;

        memset(&src, 0, sizeof(rga_buffer_t));
        memset(&dst, 0, sizeof(rga_buffer_t));
        memset(&pat, 0, sizeof(rga_buffer_t));
        memset(&src_rect, 0, sizeof(im_rect));
        memset(&dst_rect, 0, sizeof(im_rect));
        memset(&pat_rect, 0, sizeof(im_rect));

        dst_rect.x = src_rect.x = rect.left;
        dst_rect.y = src_rect.y = rect.top;
        dst_rect.width  = src_rect.width  = rect.right - rect.left;
        dst_rect.height = src_rect.height = rect.bottom -  rect.top;

        static int yuvcnt;
        int yuvIndex = 0;
        yuvcnt ++;
        yuvIndex = yuvcnt % MAX_NO_RFBC_DST_BUFFER_NUM;
        uint32_t dst_width = (uint32_t)ALIGN(src_width, 16);
        uint32_t dst_height = (uint32_t)src_height;
        if((dstBufferNoRfbc[yuvIndex] != NULL) &&
            (dst_width != dstBufferNoRfbc[yuvIndex]->getWidth() ||
            dst_height != dstBufferNoRfbc[yuvIndex]->getHeight()))
        {
            dstBufferNoRfbc[yuvIndex] = NULL;
        }
        if(dstBufferNoRfbc[yuvIndex] == NULL)
        {
            ALOGV("RFBC-Convert: new GraphicBuffer w:%d h:%d f:0x%x u:0x%x\n",
                    src_width, src_height, dstConvBufFormat, dstBufAllocUsage);
            dstBufferNoRfbc[yuvIndex] = sp<GraphicBuffer>::make(dst_width, dst_height,
                                                        dstConvBufFormat, dstBufAllocUsage);
        }

        src = wrapbuffer_GraphicBuffer(src_buf);
        src.rd_mode = IM_RKFBC64x4_MODE;
        src.format = HalRfbcToRgaFormat((int)src_buf->getPixelFormat());
        dst = wrapbuffer_GraphicBuffer(dstBufferNoRfbc[yuvIndex]);

        ret = improcess(src, dst, pat, src_rect, dst_rect, pat_rect, 0);
        if (ret != IM_STATUS_SUCCESS) {
            ALOGE("RFBC-Convert: RGA run fail! src[x=%d,y=%d,w=%d,h=%d,ws=%d,format=0x%x], "
                                    "dst[x=%d,y=%d,w=%d,h=%d,ws=%d,format=0x%x]\n",
                                    src_rect.x, src_rect.y, src_rect.width, src_rect.height,
                                    src_buf->getStride(), src_buf->getPixelFormat(),
                                    dst_rect.x, dst_rect.y, dst_rect.width, dst_rect.height,
                                    dstBufferNoRfbc[yuvIndex]->getStride(), dstBufferNoRfbc[yuvIndex]->getPixelFormat());
            ALOGE("RFBC-Convert: RGA running failed, %s\n", imStrError((IM_STATUS)ret));
        }

        return dstBufferNoRfbc[yuvIndex];
    }

  private:
    static constexpr int MAX_NO_RFBC_DST_BUFFER_NUM =2;
    sp<GraphicBuffer> dstBufferNoRfbc[MAX_NO_RFBC_DST_BUFFER_NUM];
    static constexpr int dstConvBufFormat = HAL_PIXEL_FORMAT_YCrCb_NV12;
    static constexpr uint32_t dstBufAllocUsage = GraphicBuffer::USAGE_HW_TEXTURE;

    template <typename T>
    inline static T ALIGN(T value, T base) {
        return (((value) + ((base)-1)) & ~((base)-1));
    }
}mRkRfbcCvtFunctions;

std::optional<compositionengine::LayerFE::LayerSettings> LayerFE::prepareClientComposition(
        compositionengine::LayerFE::ClientCompositionTargetSettings& targetSettings) const {
    std::optional<compositionengine::LayerFE::LayerSettings> layerSettings =
            prepareClientCompositionInternal(targetSettings);
    // Nothing to render.
    if (!layerSettings) {
        return {};
    }

    // HWC requests to clear this layer.
    if (targetSettings.clearContent) {
        prepareClearClientComposition(*layerSettings, false /* blackout */);
        return layerSettings;
    }

    // set the shadow for the layer if needed
    prepareShadowClientComposition(*layerSettings, targetSettings.viewport);

    layerSettings->borderSettings = mSnapshot->borderSettings;

    return layerSettings;
}

std::optional<compositionengine::LayerFE::LayerSettings> LayerFE::prepareClientCompositionInternal(
        compositionengine::LayerFE::ClientCompositionTargetSettings& targetSettings) const {
    SFTRACE_CALL();
    compositionengine::LayerFE::LayerSettings layerSettings;
    layerSettings.geometry.originalBounds = mSnapshot->geomLayerBounds;
    layerSettings.geometry.boundaries =
            reduce(mSnapshot->geomLayerBounds, mSnapshot->transparentRegionHint);
    layerSettings.geometry.positionTransform = mSnapshot->geomLayerTransform.asMatrix4();

    // skip drawing content if the targetSettings indicate the content will be occluded
    const bool drawContent = targetSettings.realContentIsVisible || targetSettings.clearContent;
    layerSettings.skipContentDraw = !drawContent;

    if (!mSnapshot->colorTransformIsIdentity) {
        layerSettings.colorTransform = mSnapshot->colorTransform;
    }

    const auto& roundedCornerState = mSnapshot->roundedCorner;
    layerSettings.geometry.roundedCornersRadius = roundedCornerState.radius;
    layerSettings.geometry.roundedCornersCrop = roundedCornerState.cropRect;

    layerSettings.alpha = mSnapshot->alpha;
    layerSettings.sourceDataspace = mSnapshot->dataspace;

    // Override the dataspace transfer from 170M to sRGB if the device configuration requests this.
    // We do this here instead of in buffer info so that dumpsys can still report layers that are
    // using the 170M transfer.
    if (targetSettings.treat170mAsSrgb &&
        (layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) ==
                HAL_DATASPACE_TRANSFER_SMPTE_170M) {
        layerSettings.sourceDataspace = static_cast<ui::Dataspace>(
                (layerSettings.sourceDataspace & HAL_DATASPACE_STANDARD_MASK) |
                (layerSettings.sourceDataspace & HAL_DATASPACE_RANGE_MASK) |
                HAL_DATASPACE_TRANSFER_SRGB);
    }

    // RK-code begin
    // Disable SurfaceFlinger HDR composite if hwc force overlay is enabled
    if (RKClientCompositeColorProperties_.GetDisableHDR()) {
        if (((layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) ==
             HAL_DATASPACE_TRANSFER_ST2084) ||
            ((layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) ==
             HAL_DATASPACE_TRANSFER_HLG)) {
            layerSettings.sourceDataspace = static_cast<ui::Dataspace>(
                    (layerSettings.sourceDataspace & HAL_DATASPACE_STANDARD_MASK) |
                    (layerSettings.sourceDataspace & HAL_DATASPACE_RANGE_MASK) |
                    HAL_DATASPACE_TRANSFER_SRGB);
        }
    }
    // RK-code end

    // RK-code begin current VOP do not support BT2020 SDR
    if (RKClientCompositeColorProperties_.GetBypassSDR2020() &&
        (layerSettings.sourceDataspace & HAL_DATASPACE_STANDARD_MASK) ==
                HAL_DATASPACE_STANDARD_BT2020 &&
        (layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) !=
                HAL_DATASPACE_TRANSFER_ST2084 &&
        (layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) !=
                HAL_DATASPACE_TRANSFER_HLG) {
        layerSettings.sourceDataspace = static_cast<ui::Dataspace>(
                (layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) |
                (layerSettings.sourceDataspace & HAL_DATASPACE_RANGE_MASK) |
                HAL_DATASPACE_STANDARD_BT709);
    }
    // RK-code end

    layerSettings.whitePointNits = targetSettings.whitePointNits;
    switch (targetSettings.blurSetting) {
        case LayerFE::ClientCompositionTargetSettings::BlurSetting::Enabled:
            layerSettings.backgroundBlurRadius = mSnapshot->backgroundBlurRadius;
            layerSettings.blurRegions = mSnapshot->blurRegions;
            layerSettings.blurRegionTransform = mSnapshot->localTransformInverse.asMatrix4();
            break;
        case LayerFE::ClientCompositionTargetSettings::BlurSetting::BackgroundBlurOnly:
            layerSettings.backgroundBlurRadius = mSnapshot->backgroundBlurRadius;
            break;
        case LayerFE::ClientCompositionTargetSettings::BlurSetting::BlurRegionsOnly:
            layerSettings.blurRegions = mSnapshot->blurRegions;
            layerSettings.blurRegionTransform = mSnapshot->localTransformInverse.asMatrix4();
            break;
        case LayerFE::ClientCompositionTargetSettings::BlurSetting::Disabled:
        default:
            break;
    }
    layerSettings.stretchEffect = mSnapshot->stretchEffect;
    layerSettings.edgeExtensionEffect = mSnapshot->edgeExtensionEffect;
    // Record the name of the layer for debugging further down the stack.
    layerSettings.name = mSnapshot->name;
    layerSettings.luts = mSnapshot->luts ? mSnapshot->luts : targetSettings.luts;

    if (hasEffect() && !hasBufferOrSidebandStream()) {
        prepareEffectsClientComposition(layerSettings, targetSettings);
        return layerSettings;
    }

    prepareBufferStateClientComposition(layerSettings, targetSettings);
    return layerSettings;
}

void LayerFE::prepareClearClientComposition(LayerFE::LayerSettings& layerSettings,
                                            bool blackout) const {
    layerSettings.source.buffer.buffer = nullptr;
    layerSettings.source.solidColor = half3(0.0f, 0.0f, 0.0f);
    layerSettings.disableBlending = true;
    layerSettings.bufferId = 0;
    layerSettings.frameNumber = 0;
    layerSettings.sequence = -1;

    // If layer is blacked out, force alpha to 1 so that we draw a black color layer.
    layerSettings.alpha = blackout ? 1.0f : 0.0f;
    layerSettings.name = mSnapshot->name;
}

void LayerFE::prepareEffectsClientComposition(
        compositionengine::LayerFE::LayerSettings& layerSettings,
        compositionengine::LayerFE::ClientCompositionTargetSettings& targetSettings) const {
    // If fill bounds are occluded or the fill color is invalid skip the fill settings.
    if (targetSettings.realContentIsVisible && fillsColor()) {
        // Set color for color fill settings.
        layerSettings.source.solidColor = mSnapshot->color.rgb;
    } else if (hasBlur() || drawShadows() || hasOutline()) {
        layerSettings.skipContentDraw = true;
    }
}

void LayerFE::prepareBufferStateClientComposition(
        compositionengine::LayerFE::LayerSettings& layerSettings,
        compositionengine::LayerFE::ClientCompositionTargetSettings& targetSettings) const {
    SFTRACE_CALL();
    if (CC_UNLIKELY(!mSnapshot->externalTexture)) {
        // If there is no buffer for the layer or we have sidebandstream where there is no
        // activeBuffer, then we need to return LayerSettings.
        return;
    }
    bool blackOutLayer;
    if (FlagManager::getInstance().display_protected()) {
        blackOutLayer = (mSnapshot->hasProtectedContent && !targetSettings.isProtected) ||
                (mSnapshot->isSecure && !targetSettings.isSecure);
    } else {
        blackOutLayer = (mSnapshot->hasProtectedContent && !targetSettings.isProtected) ||
                ((mSnapshot->isSecure || mSnapshot->hasProtectedContent) &&
                 !targetSettings.isSecure);
    }
    const bool bufferCanBeUsedAsHwTexture =
            mSnapshot->externalTexture->getUsage() & GraphicBuffer::USAGE_HW_TEXTURE;
    if (blackOutLayer || !bufferCanBeUsedAsHwTexture) {
        ALOGE_IF(!bufferCanBeUsedAsHwTexture, "%s is blacked out as buffer is not gpu readable",
                 mSnapshot->name.c_str());
        prepareClearClientComposition(layerSettings, true /* blackout */);
        return;
    }

    layerSettings.source.buffer.buffer = mSnapshot->externalTexture;

    if (mRKSfFeatureFlags.Nv15CvtFunc()!=RK_SfFeatureFlags::RK_NV15_BYPASS && 
        mSnapshot->externalTexture && mSnapshot->externalTexture->getPixelFormat() == Rk_Nv15CvtFunctions::HAL_PIXEL_FORMAT_YCrCb_NV12_10_) {
        const sp<GraphicBuffer> &dstGraphicBuffer = mRkNv15CvtFunctions_.compatible_rk_nv12_10_format(mSnapshot->externalTexture->getBuffer(), mSnapshot->bufferSize);
        std::shared_ptr<renderengine::ExternalTexture> externalTexture = std::make_shared<renderengine::impl::ExternalTexture>(
                                                                    dstGraphicBuffer, mSnapshot->mRenderEngineWapper->mRenderEngine,
                                                                    renderengine::impl::ExternalTexture::Usage::READABLE);
        layerSettings.source.buffer.buffer = externalTexture;
    }

    if (mRKSfFeatureFlags.UseRfbcCvt() &&
        mSnapshot->externalTexture && mRkRfbcCvtFunctions.IsRfbcFormat(mSnapshot->externalTexture->getPixelFormat())) {
        const sp<GraphicBuffer> &dstGraphicBuffer =
                mRkRfbcCvtFunctions.ConvertRfbcByRga(mSnapshot->externalTexture->getBuffer(),
                                                     mSnapshot->bufferSize,
                                                     (int)mSnapshot->externalTexture->getWidth(),
                                                     (int)mSnapshot->externalTexture->getHeight());
        std::shared_ptr<renderengine::ExternalTexture> externalTexture = std::make_shared<renderengine::impl::ExternalTexture>(
                                                                    dstGraphicBuffer, mSnapshot->mRenderEngineWapper->mRenderEngine,
                                                                    renderengine::impl::ExternalTexture::Usage::READABLE);
        layerSettings.source.buffer.buffer = externalTexture;
    }

    layerSettings.source.buffer.isOpaque = mSnapshot->contentOpaque;
    layerSettings.source.buffer.fence = mSnapshot->acquireFence;
    layerSettings.source.buffer.usePremultipliedAlpha = mSnapshot->premultipliedAlpha;
    bool hasSmpte2086 = mSnapshot->hdrMetadata.validTypes & HdrMetadata::SMPTE2086;
    bool hasCta861_3 = mSnapshot->hdrMetadata.validTypes & HdrMetadata::CTA861_3;
    float maxLuminance = 0.f;
    if (hasSmpte2086 && hasCta861_3) {
        maxLuminance = std::min(mSnapshot->hdrMetadata.smpte2086.maxLuminance,
                                mSnapshot->hdrMetadata.cta8613.maxContentLightLevel);
    } else if (hasSmpte2086) {
        maxLuminance = mSnapshot->hdrMetadata.smpte2086.maxLuminance;
    } else if (hasCta861_3) {
        maxLuminance = mSnapshot->hdrMetadata.cta8613.maxContentLightLevel;
    } else {
        switch (layerSettings.sourceDataspace & HAL_DATASPACE_TRANSFER_MASK) {
            case HAL_DATASPACE_TRANSFER_ST2084:
            case HAL_DATASPACE_TRANSFER_HLG:
                // Behavior-match previous releases for HDR content
                maxLuminance = defaultMaxLuminance;
                break;
        }
    }
    layerSettings.source.buffer.maxLuminanceNits = maxLuminance;
    layerSettings.frameNumber = mSnapshot->frameNumber;
    layerSettings.bufferId = mSnapshot->externalTexture->getId();
    layerSettings.sequence = mSnapshot->sequence;

    const bool useFiltering = targetSettings.needsFiltering ||
                              mSnapshot->geomLayerTransform.needsBilinearFiltering();

    // Query the texture matrix given our current filtering mode.
    float textureMatrix[16];
    getDrawingTransformMatrix(layerSettings.source.buffer.buffer, mSnapshot->geomContentCrop,
                              mSnapshot->geomBufferTransform, useFiltering,
                              textureMatrix);

    if (mSnapshot->geomBufferUsesDisplayInverseTransform) {
        /*
         * the code below applies the primary display's inverse transform to
         * the texture transform
         */
        uint32_t transform = SurfaceFlinger::getActiveDisplayRotationFlags();
        mat4 tr = inverseOrientation(transform);

        /**
         * TODO(b/36727915): This is basically a hack.
         *
         * Ensure that regardless of the parent transformation,
         * this buffer is always transformed from native display
         * orientation to display orientation. For example, in the case
         * of a camera where the buffer remains in native orientation,
         * we want the pixels to always be upright.
         */
        const auto parentTransform = mSnapshot->parentTransform;
        tr = tr * inverseOrientation(parentTransform.getOrientation());

        // and finally apply it to the original texture matrix
        const mat4 texTransform(mat4(static_cast<const float*>(textureMatrix)) * tr);
        memcpy(textureMatrix, texTransform.asArray(), sizeof(textureMatrix));
    }

    const Rect win{layerSettings.geometry.boundaries};
    float bufferWidth = static_cast<float>(mSnapshot->bufferSize.getWidth());
    float bufferHeight = static_cast<float>(mSnapshot->bufferSize.getHeight());

    // Layers can have a "buffer size" of [0, 0, -1, -1] when no display frame has
    // been set and there is no parent layer bounds. In that case, the scale is meaningless so
    // ignore them.
    if (!mSnapshot->bufferSize.isValid()) {
        bufferWidth = float(win.right) - float(win.left);
        bufferHeight = float(win.bottom) - float(win.top);
    }

    const float scaleHeight = (float(win.bottom) - float(win.top)) / bufferHeight;
    const float scaleWidth = (float(win.right) - float(win.left)) / bufferWidth;
    const float translateY = float(win.top) / bufferHeight;
    const float translateX = float(win.left) / bufferWidth;

    // Flip y-coordinates because GLConsumer expects OpenGL convention.
    mat4 tr = mat4::translate(vec4(.5f, .5f, 0.f, 1.f)) * mat4::scale(vec4(1.f, -1.f, 1.f, 1.f)) *
            mat4::translate(vec4(-.5f, -.5f, 0.f, 1.f)) *
            mat4::translate(vec4(translateX, translateY, 0.f, 1.f)) *
            mat4::scale(vec4(scaleWidth, scaleHeight, 1.0f, 1.0f));

    layerSettings.source.buffer.useTextureFiltering = useFiltering;
    layerSettings.source.buffer.textureTransform =
            mat4(static_cast<const float*>(textureMatrix)) * tr;

    return;
}

void LayerFE::prepareShadowClientComposition(LayerFE::LayerSettings& caster,
                                             const Rect& layerStackRect) const {
    ShadowSettings state = mSnapshot->shadowSettings;
    if (state.length <= 0.f || (state.ambientColor.a <= 0.f && state.spotColor.a <= 0.f)) {
        return;
    }

    // Shift the spot light x-position to the middle of the display and then
    // offset it by casting layer's screen pos.
    state.lightPos.x =
            (static_cast<float>(layerStackRect.width()) / 2.f) - mSnapshot->transformedBounds.left;
    state.lightPos.y -= mSnapshot->transformedBounds.top;
    caster.shadow = state;
}

void LayerFE::onPictureProfileCommitted() {
    mCompositionResult.wasPictureProfileCommitted = true;
    mCompositionResult.pictureProfileHandle = mSnapshot->pictureProfileHandle;
}

CompositionResult LayerFE::stealCompositionResult() {
    CompositionResult result;
    std::swap(mCompositionResult, result);
    return result;
}

const char* LayerFE::getDebugName() const {
    return mName.c_str();
}

const LayerMetadata* LayerFE::getMetadata() const {
    return &mSnapshot->layerMetadata;
}

const LayerMetadata* LayerFE::getRelativeMetadata() const {
    return &mSnapshot->relativeLayerMetadata;
}

int32_t LayerFE::getSequence() const {
    return static_cast<int32_t>(mSnapshot->uniqueSequence);
}

bool LayerFE::hasRoundedCorners() const {
    return mSnapshot->roundedCorner.hasRoundedCorners();
}

void LayerFE::setWasClientComposed(const sp<Fence>& fence) {
    mCompositionResult.lastClientCompositionFence = fence;
}

bool LayerFE::hasBufferOrSidebandStream() const {
    return mSnapshot->externalTexture || mSnapshot->sidebandStream;
}

bool LayerFE::fillsColor() const {
    return mSnapshot->color.r >= 0.0_hf && mSnapshot->color.g >= 0.0_hf &&
            mSnapshot->color.b >= 0.0_hf;
}

bool LayerFE::hasBlur() const {
    return mSnapshot->backgroundBlurRadius > 0 || mSnapshot->blurRegions.size() > 0;
}

bool LayerFE::hasOutline() const {
    return mSnapshot->borderSettings.strokeWidth > 0;
}

bool LayerFE::drawShadows() const {
    return mSnapshot->shadowSettings.length > 0.f &&
            (mSnapshot->shadowSettings.ambientColor.a > 0 ||
             mSnapshot->shadowSettings.spotColor.a > 0);
};

const sp<GraphicBuffer> LayerFE::getBuffer() const {
    return mSnapshot->externalTexture ? mSnapshot->externalTexture->getBuffer() : nullptr;
}

void LayerFE::setReleaseFence(const FenceResult& releaseFence) {
    // Promises should not be fulfilled more than once. This case can occur if virtual
    // displays with the same layerstack ID are being created and destroyed in quick
    // succession, such as in tests. This would result in a race condition in which
    // multiple displays have the same layerstack ID within the same vsync interval.
    if (mReleaseFencePromiseStatus == ReleaseFencePromiseStatus::FULFILLED) {
        return;
    }

    if (releaseFence.has_value()) {
        if (FlagManager::getInstance().monitor_buffer_fences()) {
            if (auto strongBuffer = mReleasedBuffer.promote()) {
                strongBuffer->getDependencyMonitor()
                        .addAccessCompletion(FenceTime::makeValid(releaseFence.value()), "HWC");
            }
        }
    }
    mReleaseFence.set_value(releaseFence);
    mReleaseFencePromiseStatus = ReleaseFencePromiseStatus::FULFILLED;
}

// LayerFEs are reused and a new fence needs to be created whevever a buffer is latched.
ftl::Future<FenceResult> LayerFE::createReleaseFenceFuture() {
    if (mReleaseFencePromiseStatus == ReleaseFencePromiseStatus::INITIALIZED) {
        LOG_ALWAYS_FATAL("Attempting to create a new promise while one is still unfulfilled.");
    }
    mReleaseFence = std::promise<FenceResult>();
    mReleaseFencePromiseStatus = ReleaseFencePromiseStatus::INITIALIZED;
    return mReleaseFence.get_future();
}

LayerFE::ReleaseFencePromiseStatus LayerFE::getReleaseFencePromiseStatus() {
    return mReleaseFencePromiseStatus;
}

void LayerFE::setReleasedBuffer(sp<GraphicBuffer> buffer) {
    mReleasedBuffer = std::move(buffer);
}

void LayerFE::setLastHwcState(const LayerFE::HwcLayerDebugState &state) {
    mLastHwcState = state;
}

const LayerFE::HwcLayerDebugState& LayerFE::getLastHwcState() const {
    return mLastHwcState;
};

} // namespace android
