/* Included only by the optional videocodecd build. Reuses this translation
 * unit's derived-object ABI, registration functions and CFNumber helper. */
#include "tile_kvz.h"
#include <math.h>
#include <os/log.h>
#include <stddef.h>

#define TILE_UNAVAILABLE (-12782)
struct tile_state {
    VTEncoderSessionRef session; /* borrowed encoder-session cell, never a CF object */
    int width, height;
    bool invalid, lock_ready;
    struct tile_policy policy;
    CMVideoFormatDescriptionRef format;
    pthread_mutex_t lock;
};
static const kvz_api *tile_api;
static pthread_mutex_t codec_lock = PTHREAD_MUTEX_INITIALIZER;
static OSStatus (*tile_attributes)(VTEncoderSessionRef,uint64_t,CFDictionaryRef);
static OSStatus (*tile_requirements)(VTEncoderSessionRef,CFDictionaryRef,CFDictionaryRef);
static OSStatus (*tile_emit)(VTEncoderSessionRef,uint64_t,OSStatus,uint32_t,CMSampleBufferRef);

static CFMutableDictionaryRef tile_dict(void)
{
    return CFDictionaryCreateMutable(NULL,0,&kCFTypeDictionaryKeyCallBacks,&kCFTypeDictionaryValueCallBacks);
}
static bool tile_number(CFMutableDictionaryRef d, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL,kCFNumberIntType,&value);
    if (!n) return false;
    CFDictionarySetValue(d,key,n);
    CFRelease(n);
    return true;
}
static OSStatus tile_start(CMBaseObjectRef o, VTEncoderSessionRef session, CFDictionaryRef spec,
    uint64_t dims, const void *extra)
{
    (void)extra;
    struct tile_state *s = derived_storage(o);
    int w = (int32_t)dims, h = (int32_t)(dims>>32);
    if (!session || !tile_dims(w,h)) return TILE_UNAVAILABLE;
    pthread_mutex_lock(&s->lock);
    bool started = s->session || s->invalid;
    pthread_mutex_unlock(&s->lock);
    if (started) return ERR_PARAM;
    if (spec && CFDictionaryGetValue(spec,CFSTR("RequireHardwareAcceleratedVideoEncoder")) == kCFBooleanTrue) {
        os_log(OS_LOG_DEFAULT,"mapple hvc1 hardware required at tile start");
        return TILE_UNAVAILABLE;
    }
    CFMutableDictionaryRef req = tile_dict(), attrs = tile_dict();
    const void *formats[2];
    int video = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    int full = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    formats[0] = CFNumberCreate(NULL,kCFNumberIntType,&video);
    formats[1] = CFNumberCreate(NULL,kCFNumberIntType,&full);
    CFArrayRef fmts = formats[0] && formats[1] ? CFArrayCreate(NULL,formats,2,&kCFTypeArrayCallBacks) : NULL;
    OSStatus st = ERR_ALLOC;
    if (!req || !attrs || !fmts ||
        !tile_number(req,CFSTR("HorizontalOffsetAlignment"),tile_offset_align) ||
        !tile_number(req,CFSTR("VerticalOffsetAlignment"),tile_offset_align)) goto done;
    /* No row or plane alignment: CMPhoto copies every tile of a buffer without an IOSurface when a plane alignment
     * is set, and the copy loses the canvas's clean aperture and colour attachments. */
    CFDictionarySetValue(req,CFSTR("EncoderSupportsSourcePadding"),kCFBooleanTrue);
    CFDictionarySetValue(attrs,kCVPixelBufferPixelFormatTypeKey,fmts);
    os_log(OS_LOG_DEFAULT,"mapple hvc1 tile start %dx%d hardware preference %d",w,h,
        spec && CFDictionaryGetValue(spec,CFSTR("EnableHardwareAcceleratedVideoEncoder"))==kCFBooleanTrue);
    st = tile_attributes(session,dims,attrs);
    if (!st) st = tile_requirements(session,attrs,req);
    if (!st) {
        pthread_mutex_lock(&s->lock);
        if (s->invalid || s->session) st = ERR_PARAM;
        else { s->width = w; s->height = h; s->session = session; }
        pthread_mutex_unlock(&s->lock);
    }
done:
    if (req) CFRelease(req);
    if (attrs) CFRelease(attrs);
    if (fmts) CFRelease(fmts);
    if (formats[0]) CFRelease(formats[0]);
    if (formats[1]) CFRelease(formats[1]);
    return st;
}
static OSStatus tile_apply(struct tile_policy *p, CFStringRef key, CFTypeRef value)
{
    double n;
    if (CFEqual(key,CFSTR("Quality")) || CFEqual(key,CFSTR("InitialQPI"))) {
        if (!number_of(value,&n) || !isfinite(n)) return ERR_PARAM;
        if (CFEqual(key,CFSTR("Quality"))) {
            if (n < 0 || n > 1) return ERR_PARAM;
            p->qp = (int)lround(40-24*n);
        } else {
            if (n < 0 || n > 51 || n != floor(n)) return ERR_PARAM;
            p->qp = (int)n;
        }
    } else if (CFEqual(key,CFSTR("ProfileLevel"))) {
        /* CMPhoto asks for MainStill for a single 8-bit 4:2:0 picture. */
        if (!CFEqual(value,CFSTR("HEVC_Main_AutoLevel")) && !CFEqual(value,CFSTR("HEVC_MainStill_AutoLevel")))
            return ERR_NOT_SUPPORTED;
    } else if (CFEqual(key,CFSTR("AllowTemporalCompression")) || CFEqual(key,CFSTR("AllowFrameReordering")) ||
               CFEqual(key,CFSTR("Lossless"))) {
        if (value != kCFBooleanFalse) return ERR_NOT_SUPPORTED;
    } else if (CFEqual(key,CFSTR("ColorPrimaries")) || CFEqual(key,CFSTR("TransferFunction")) ||
               CFEqual(key,CFSTR("YCbCrMatrix"))) {
        if (CFGetTypeID(value) != CFStringGetTypeID()) return ERR_PARAM;
        int *field, code;
        if (CFEqual(key,CFSTR("ColorPrimaries"))) {
            field = &p->prim; code = CVColorPrimariesGetIntegerCodePointForString(value);
        } else if (CFEqual(key,CFSTR("TransferFunction"))) {
            field = &p->transfer; code = CVTransferFunctionGetIntegerCodePointForString(value);
        } else {
            field = &p->matrix; code = CVYCbCrMatrixGetIntegerCodePointForString(value);
        }
        if (code < 0 || code > 127) return ERR_NOT_SUPPORTED;
        *field = code;
    } else if (CFEqual(key,CFSTR("ChromaLocationTopField")) || CFEqual(key,CFSTR("ChromaLocationBottomField"))) {
        const CFStringRef values[] = { kCVImageBufferChromaLocation_Left, kCVImageBufferChromaLocation_Center,
            kCVImageBufferChromaLocation_TopLeft, kCVImageBufferChromaLocation_Top,
            kCVImageBufferChromaLocation_BottomLeft, kCVImageBufferChromaLocation_Bottom };
        for (int i=0; i<6; i++) if (CFEqual(value,values[i])) { p->chroma = i; return 0; }
        return ERR_NOT_SUPPORTED;
    } else if (CFEqual(key,CFSTR("InputPixelFormat"))) {
        if (!number_of(value,&n) || (n != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
            n != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange)) return ERR_NOT_SUPPORTED;
    } else {
        /* CMPhoto's queue, use and firmware tuning hints have no SW counterpart. */
        const CFStringRef hints[] = { CFSTR("Usage"), CFSTR("MaxKeyFrameInterval"), CFSTR("SourceFrameCount"),
            CFSTR("InputQueueMaxCount"), CFSTR("AllowPixelTransfer"), CFSTR("Priority"), CFSTR("RealTime"),
            CFSTR("InitialQPP"), CFSTR("EnableRCDriver"), CFSTR("EnableRCFW"),
            CFSTR("QuantizationScalingMatrixPreset"), CFSTR("EnableQPModulation") };
        for (size_t i=0; i<sizeof hints / sizeof hints[0]; i++) if (CFEqual(key,hints[i])) return 0;
        return ERR_NOT_SUPPORTED;
    }
    return 0;
}
static OSStatus tile_set(CMBaseObjectRef o, CFStringRef k, CFTypeRef v)
{
    if (!k || !v) return ERR_PARAM;
    struct tile_state *s = derived_storage(o);
    pthread_mutex_lock(&s->lock);
    OSStatus st = tile_apply(&s->policy,k,v);
    pthread_mutex_unlock(&s->lock);
    os_log(OS_LOG_DEFAULT,"mapple hvc1 property %{public}@ = %{public}@: %d",k,v,(int)st);
    return st;
}
struct tile_updates { struct tile_policy policy; OSStatus status; };
static void tile_update(const void *k,const void *v,void *ctx)
{
    struct tile_updates *u = ctx;
    if (!u->status && !CFEqual(k,CFSTR("InitialQPI"))) u->status = tile_apply(&u->policy,k,v);
}
static OSStatus tile_set_many(CMBaseObjectRef o, CFDictionaryRef d)
{
    if (!d) return ERR_PARAM;
    struct tile_state *s = derived_storage(o);
    pthread_mutex_lock(&s->lock);
    CFTypeRef top = CFDictionaryGetValue(d,CFSTR("ChromaLocationTopField"));
    CFTypeRef bottom = CFDictionaryGetValue(d,CFSTR("ChromaLocationBottomField"));
    struct tile_updates u = {s->policy, top && bottom && !CFEqual(top,bottom) ? ERR_NOT_SUPPORTED : 0};
    CFDictionaryApplyFunction(d,tile_update,&u);
    CFTypeRef qp = CFDictionaryGetValue(d,CFSTR("InitialQPI"));
    if (!u.status && qp) u.status = tile_apply(&u.policy,CFSTR("InitialQPI"),qp);
    if (!u.status) s->policy = u.policy;
    pthread_mutex_unlock(&s->lock);
    os_log(OS_LOG_DEFAULT,"mapple hvc1 properties %{public}@: %d",d,(int)u.status);
    return u.status;
}
static OSStatus tile_supported(CMBaseObjectRef o, CFDictionaryRef *out)
{
    (void)o;
    if (!out) return ERR_PARAM;
    CFMutableDictionaryRef d = tile_dict();
    if (!d) return ERR_ALLOC;
    /* A tile session passes the encoder only the keys listed here; any other key is -12900 there. */
    const struct { CFStringRef key; CFStringRef *type; } keys[] = {
        { CFSTR("Quality"), &k_prop_type_number }, { CFSTR("InitialQPI"), &k_prop_type_number },
        { CFSTR("ProfileLevel"), &k_prop_type_enum }, { CFSTR("AllowTemporalCompression"), &k_prop_type_boolean },
        { CFSTR("AllowFrameReordering"), &k_prop_type_boolean }, { CFSTR("Lossless"), &k_prop_type_boolean },
        { CFSTR("ColorPrimaries"), &k_prop_type_enum }, { CFSTR("TransferFunction"), &k_prop_type_enum },
        { CFSTR("YCbCrMatrix"), &k_prop_type_enum }, { CFSTR("ChromaLocationTopField"), &k_prop_type_enum },
        { CFSTR("ChromaLocationBottomField"), &k_prop_type_enum }, { CFSTR("InputPixelFormat"), &k_prop_type_number },
        { CFSTR("Usage"), &k_prop_type_number }, { CFSTR("MaxKeyFrameInterval"), &k_prop_type_number },
        { CFSTR("SourceFrameCount"), &k_prop_type_number }, { CFSTR("InputQueueMaxCount"), &k_prop_type_number },
        { CFSTR("AllowPixelTransfer"), &k_prop_type_boolean }, { CFSTR("Priority"), &k_prop_type_number },
        { CFSTR("RealTime"), &k_prop_type_boolean }, { CFSTR("InitialQPP"), &k_prop_type_number },
        { CFSTR("EnableRCDriver"), &k_prop_type_boolean }, { CFSTR("EnableRCFW"), &k_prop_type_boolean },
        { CFSTR("QuantizationScalingMatrixPreset"), &k_prop_type_number },
        { CFSTR("EnableQPModulation"), &k_prop_type_boolean },
    };
    for (size_t i=0; i<sizeof keys / sizeof keys[0]; i++) add_supported(d,keys[i].key,*keys[i].type);
    *out = d;
    return 0;
}
static OSStatus tile_get(CMBaseObjectRef o,CFStringRef k,CFAllocatorRef a,void *out)
{
    if (!out || !k) return ERR_PARAM;
    CFTypeRef result = NULL;
    if (CFEqual(k,CFSTR("UsingHardwareAcceleratedVideoEncoder"))) result = CFRetain(kCFBooleanFalse);
    else if (CFEqual(k,CFSTR("ProfileLevel"))) result = CFRetain(CFSTR("HEVC_Main_AutoLevel"));
    else {
        struct tile_state *s = derived_storage(o);
        pthread_mutex_lock(&s->lock);
        int qp = s->policy.qp;
        pthread_mutex_unlock(&s->lock);
        if (CFEqual(k,CFSTR("InitialQPI"))) result = CFNumberCreate(a,kCFNumberIntType,&qp);
        else if (CFEqual(k,CFSTR("Quality"))) {
            double q = fmin(1.0,fmax(0.0,(40-qp)/24.0));
            result = CFNumberCreate(a,kCFNumberDoubleType,&q);
        } else return ERR_NOT_SUPPORTED;
    }
    *(CFTypeRef *)out = result;
    return result ? 0 : ERR_ALLOC;
}
static OSStatus tile_input(kvz_picture *pic,CVPixelBufferRef pb,int x,int y,int rw,int rh)
{
    if (CVPixelBufferGetPlaneCount(pb) != 2 || x < 0 || y < 0 || (x%2) || (y%2)) return ERR_PARAM;
    CVReturn st = CVPixelBufferLockBaseAddress(pb,kCVPixelBufferLock_ReadOnly);
    if (st) return st;
    bool ok = true;
    for (unsigned c=0; c<3 && ok; c++) {
        unsigned plane = c != 0, scale = 1u<<plane;
        ok = tile_copy(pic->data[c],pic->stride/scale,pic->width/scale,pic->height/scale,
            CVPixelBufferGetBaseAddressOfPlane(pb,plane),CVPixelBufferGetBytesPerRowOfPlane(pb,plane),
            CVPixelBufferGetWidthOfPlane(pb,plane),CVPixelBufferGetHeightOfPlane(pb,plane),
            x/(int)scale,y/(int)scale,(rw+plane)/scale,(rh+plane)/scale,scale,c==2);
    }
    st = CVPixelBufferUnlockBaseAddress(pb,kCVPixelBufferLock_ReadOnly);
    return ok ? st : ERR_PARAM;
}
#include "tile_sample.h"
static OSStatus tile_encode(CMBaseObjectRef o,uint64_t token,CVPixelBufferRef pb,uint64_t offset,
    uint64_t dims,CFDictionaryRef opts,uint32_t *flags)
{
    struct tile_state *s = derived_storage(o);
    int rw=(int32_t)dims, rh=(int32_t)(dims>>32);
    if (flags) *flags=0;
    if (!pb || (opts && CFDictionaryContainsKey(opts,CFSTR("ReconstructedPixelBuffer")))) return TILE_UNAVAILABLE;
    OSType fmt = CVPixelBufferGetPixelFormatType(pb);
    CFDictionaryRef att = CVBufferCopyAttachments(pb,kCVAttachmentMode_ShouldPropagate);
    os_log(OS_LOG_DEFAULT,"mapple hvc1 tile %llu: buffer %zux%zu '%{public}.4s' iosurface %d at %d,%d size %dx%d, attachments %{public}@",
        (unsigned long long)token,CVPixelBufferGetWidth(pb),CVPixelBufferGetHeight(pb),(const char *)&(OSType){OSSwapHostToBigInt32(fmt)},
        CVPixelBufferGetIOSurface(pb) != NULL,
        (int32_t)offset,(int32_t)(offset>>32),rw,rh,att);
    if (att) CFRelease(att);
    if (fmt!=kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && fmt!=kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)
        return TILE_UNAVAILABLE;
    pthread_mutex_lock(&s->lock);
    OSStatus st = ERR_PARAM;
    CMSampleBufferRef sample = NULL;
    VTEncoderSessionRef session = s->session;
    if (s->invalid || !session || rw<1 || rw>s->width || rh<1 || rh>s->height) goto done;
    struct tile_policy policy = s->policy;
    policy.full = fmt==kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    kvz_picture *pic = tile_api->picture_alloc(s->width,s->height);
    if (!pic) { st=ERR_ALLOC; goto done; }
    st = tile_input(pic,pb,(int32_t)offset,(int32_t)(offset>>32),rw,rh);
    uint8_t *au = NULL;
    size_t len = 0;
    if (!st) {
        pthread_mutex_lock(&codec_lock);
        if (!tile_compress(tile_api,pic,&policy,&au,&len)) st=ERR_ENCODER;
        pthread_mutex_unlock(&codec_lock);
    }
    tile_api->picture_free(pic);
    if (!st) st = tile_sample(&s->format,au,len,&sample);
    free(au);
done:
    /* Synchronous call. Keep the borrowed cell live through emission.
     * Recursive session lock permits same-thread callback reentry. */
    CFRetain(o);
    if (!st) st = tile_emit(session,token,0,0,sample);
    pthread_mutex_unlock(&s->lock);
    if (sample) CFRelease(sample);
    CFRelease(o);
    return st;
}
static OSStatus tile_prepare(CMBaseObjectRef o,int flag)
{
    (void)flag;
    struct tile_state *s=derived_storage(o);
    pthread_mutex_lock(&s->lock);
    OSStatus st = s->session && !s->invalid ? 0 : ERR_PARAM;
    pthread_mutex_unlock(&s->lock);
    return st;
}
static OSStatus tile_complete(CMBaseObjectRef o)
{
    struct tile_state *s=derived_storage(o);
    pthread_mutex_lock(&s->lock);
    pthread_mutex_unlock(&s->lock);
    return 0;
}
static OSStatus tile_invalidate(CMBaseObjectRef o)
{
    struct tile_state *s=derived_storage(o);
    if (!s->lock_ready) return 0;
    pthread_mutex_lock(&s->lock);
    s->invalid=true;
    s->session=NULL;
    if (s->format) { CFRelease(s->format); s->format=NULL; }
    pthread_mutex_unlock(&s->lock);
    return 0;
}
static void tile_finalize(CMBaseObjectRef o)
{
    struct tile_state *s=derived_storage(o);
    if (!s->lock_ready) return;
    tile_invalidate(o);
    pthread_mutex_destroy(&s->lock);
}
static OSStatus tile_video_start(CMBaseObjectRef o,VTEncoderSessionRef session,uint64_t dims,CFDictionaryRef extra)
{
    (void)o; (void)session; (void)dims; (void)extra;
    return TILE_UNAVAILABLE;
}
static const struct base_class tile_base = {
    .version=1,.storage_size=sizeof(struct tile_state),.invalidate=tile_invalidate,.finalize=tile_finalize,
    .copy_property=tile_get,.set_property=tile_set
};
static const struct encoder_class tile_class = {
    .version=3,.start_session=tile_video_start,.copy_supported_property_dictionary=tile_supported,
    .set_properties=tile_set_many,.rest={[9]=tile_start,[10]=tile_prepare,[11]=tile_encode,[12]=tile_complete}
};
_Static_assert(offsetof(struct encoder_class,rest[9])==0x88 && offsetof(struct encoder_class,rest[12])==0xa0,
    "22H374 arm64 encoder layout");
static const struct vtable tile_table={NULL,&tile_base,&tile_class};
static OSStatus tile_create(FourCharCode codec,CFAllocatorRef alloc,CMBaseObjectRef *out)
{
    if (codec!=kCMVideoCodecType_HEVC || !out) return ERR_PARAM;
    OSStatus st=derived_create(alloc,&tile_table,encoder_class_id(),out);
    if (st) return st;
    struct tile_state *s=derived_storage(*out);
    memset(s,0,sizeof *s);
    s->policy=(struct tile_policy){22,0,2,2,2,0};
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a)==0) {
        s->lock_ready = pthread_mutexattr_settype(&a,PTHREAD_MUTEX_RECURSIVE)==0 &&
            pthread_mutex_init(&s->lock,&a)==0;
        pthread_mutexattr_destroy(&a);
    }
    if (!s->lock_ready) { CFRelease(*out); *out=NULL; return ERR_ALLOC; }
    return 0;
}
bool mapple_tile_register(void)
{
    void *vt=dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox",RTLD_LAZY);
    tile_api=kvz_api_get(8);
    if (!vt || !tile_api || !derived_create || !derived_storage || !encoder_class_id || !register_encoder) return false;
    tile_attributes=dlsym(vt,"VTTileEncoderSessionSetTileAttributes");
    tile_requirements=dlsym(vt,"VTTileEncoderSessionSetTileEncodeRequirements");
    tile_emit=dlsym(vt,"VTEncoderSessionEmitEncodedTile");
    if (!tile_attributes || !tile_requirements || !tile_emit) return false;
    CFMutableDictionaryRef d=tile_dict();
    if (!d) return false;
    CFDictionarySetValue(d,CFSTR("CMClassImplementationID"),CFSTR("org.openmapple.videoencoder.kvazaar.tiles"));
    CFDictionarySetValue(d,CFSTR("IsHardwareAccelerated"),kCFBooleanFalse);
    const void *main_profiles[]={CFSTR("HEVC_Main_AutoLevel"),CFSTR("HEVC_MainStill_AutoLevel")};
    CFArrayRef profiles=CFArrayCreate(NULL,main_profiles,2,&kCFTypeArrayCallBacks);
    if (!profiles) { CFRelease(d); return false; }
    CFDictionarySetValue(d,CFSTR("SupportedProfileArray"),profiles);
    CFRelease(profiles);
    OSStatus st=register_encoder(kCMVideoCodecType_HEVC,d,tile_create);
    CFRelease(d);
    os_log(OS_LOG_DEFAULT,"mapple hvc1 tile registration %d",(int)st);
    return !st;
}
