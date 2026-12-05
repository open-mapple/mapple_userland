static OSStatus tile_sample(CMVideoFormatDescriptionRef *cached,uint8_t *au,size_t len,CMSampleBufferRef *out)
{
    struct tile_units u;
    if (!tile_split(au,len,&u,NULL,tile_stream_limit)) return ERR_ENCODER;
    CMVideoFormatDescriptionRef fmt = NULL;
    CMBlockBufferRef block = NULL;
    char *dst = NULL;
    OSStatus st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL,3,u.ps,u.ps_len,4,NULL,&fmt);
    if (st) goto done;
    CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fmt,kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    CFDataRef hvcc = atoms && CFGetTypeID(atoms)==CFDictionaryGetTypeID() ? CFDictionaryGetValue(atoms,CFSTR("hvcC")) : NULL;
    if (!hvcc || CFGetTypeID(hvcc)!=CFDataGetTypeID() ||
        !tile_hvcc(CFDataGetBytePtr(hvcc),CFDataGetLength(hvcc),&u)) { st=ERR_ENCODER; goto done; }
    if ((*cached) && !CMFormatDescriptionEqual((*cached),fmt)) { st=ERR_NOT_SUPPORTED; goto done; }
    if (!(*cached)) (*cached) = (CMVideoFormatDescriptionRef)CFRetain(fmt);
    size_t size = u.sample_len;
    st = CMBlockBufferCreateWithMemoryBlock(NULL,NULL,size,NULL,NULL,0,size,kCMBlockBufferAssureMemoryNowFlag,&block);
    if (!st) st = CMBlockBufferGetDataPointer(block,0,NULL,NULL,&dst);
    if (!st && !tile_split(au,len,&u,(uint8_t *)dst,size)) st = ERR_ENCODER;
    CMSampleTimingInfo timing = {kCMTimeInvalid,kCMTimeZero,kCMTimeInvalid};
    if (!st) st = CMSampleBufferCreateReady(NULL,block,(*cached),1,1,&timing,1,&size,out);
done:
    if (block) CFRelease(block);
    if (fmt) CFRelease(fmt);
    return st;
}
