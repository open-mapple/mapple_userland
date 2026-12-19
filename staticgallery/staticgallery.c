/*
 * staticgallery.dylib: the wallpaper gallery's cells as still images instead of live posters.
 *
 * PosterBoard's gallery keeps one asset state per cell (_PBFPosterGalleryAssetState). It shows the poster live when
 * -willUseLivePreview is YES; otherwise PBFPosterGalleryAssetHelper asks the preview generator for an image, made once
 * and kept in the snapshot cache. PosterBoard itself turns live previews off on A10 devices (PRIsLowQualityDevice:
 * HardwarePlatform t8010 or t8011); this gives the same answer here. The lock screen, the editor after a cell is tapped
 * and the set wallpaper do not use this class and stay live.
 *
 * The kernel puts it into PosterBoard alone (/usr/lib/mapple, mp_gallery: on unless 0); it is no tweak, and the
 * jailbreak's switch and safe boot leave it on.
 */
#include <objc/runtime.h>
#include <os/log.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

static bool
no_live_preview(id self, SEL cmd)
{
	(void)self;
	(void)cmd;
	return false;
}

__attribute__((constructor)) static void
staticgallery_init(void)
{
	if (strcmp(getprogname(), "PosterBoard") != 0) {
		return;
	}
	Class c = objc_getClass("_PBFPosterGalleryAssetState");
	Method m = c ? class_getInstanceMethod(c, sel_registerName("willUseLivePreview")) : NULL;
	if (m == NULL) {
		os_log(OS_LOG_DEFAULT, "staticgallery: -[_PBFPosterGalleryAssetState willUseLivePreview] not found, gallery left live");
		return;
	}
	method_setImplementation(m, (IMP)no_live_preview);
	os_log(OS_LOG_DEFAULT, "staticgallery: gallery cells use still images");
}
