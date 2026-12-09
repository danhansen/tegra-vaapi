// Hardware regression: a downloaded image must own a stable, writable snapshot.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <drm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#define VA(call) do { VAStatus st=(call); if (st != VA_STATUS_SUCCESS) { fprintf(stderr,"%s: %s\n",#call,vaErrorStr(st)); exit(1); } } while (0)

static void samples(VADisplay va, VAImage *im, unsigned seed, int write)
{
    void *mapped;
    VA(vaMapBuffer(va, im->buf, &mapped));
    for (unsigned plane = 0; plane < 2; ++plane) {
        for (unsigned y = 0; y < (im->height >> plane); ++y) {
            uint8_t *row = (uint8_t *)mapped + im->offsets[plane] + y * im->pitches[plane];
            for (unsigned x = 0; x < im->width; ++x) {
                unsigned v = x * 3 + y * 5 + seed + 11 * plane;
                if (im->format.fourcc == VA_FOURCC_P010) {
                    uint16_t sample = (v & 1023) << 6;
                    if (write) ((uint16_t *)row)[x] = sample;
                    else if (((uint16_t *)row)[x] != sample) exit(2);
                } else if (write) row[x] = v;
                else if (row[x] != (uint8_t)v) exit(2);
            }
        }
    }
    VA(vaUnmapBuffer(va, im->buf));
}

static void check(VADisplay va, unsigned fourcc, unsigned format, unsigned width)
{
    const unsigned height = 256;
    uint64_t modifier = DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D(0,1,0,0xfe,4);
    VADRMFormatModifierList mods[2] = {{1,&modifier},{1,&modifier}};
    VASurfaceAttrib attr = {VASurfaceAttribDRMFormatModifiers, VA_SURFACE_ATTRIB_SETTABLE,
        {.type=VAGenericValueTypePointer,.value.p=mods}};
    VASurfaceID s[2];
    VAImage img[3]; VAImageFormat f={.fourcc=fourcc};
    VA(vaCreateSurfaces(va, format, width, height, s, 2, &attr, 1));
    for (unsigned i=0;i<3;++i) VA(vaCreateImage(va,&f,width,height,&img[i]));
    for (unsigned i=0;i<2;++i) {
        samples(va,&img[0],i*27,1);
        VA(vaPutImage(va,s[0],img[0].image_id,0,0,width,height,0,0,width,height));
        VA(vaGetImage(va,s[0],0,0,width,height,img[i+1].image_id));
    }
    VA(vaDestroySurfaces(va,s,1));
    samples(va,&img[1],0,0);
    samples(va,&img[2],27,0);
    samples(va,&img[1],97,1);
    VA(vaPutImage(va,s[1],img[1].image_id,0,0,width,height,0,0,width,height));
    VA(vaGetImage(va,s[1],0,0,width,height,img[2].image_id));
    samples(va,&img[2],97,0);
    for (unsigned i=0;i<3;++i) VA(vaDestroyImage(va,img[i].image_id));
    VA(vaDestroySurfaces(va,s+1,1));
}

int main(void)
{
    int fd=open("/dev/dri/renderD128", O_RDWR);
    if (fd<0) return 1;
    VADisplay va=vaGetDisplayDRM(fd);
    int major, minor;
    VA(vaInitialize(va,&major,&minor));
    for (unsigned w=510;w<=512;w+=2) {
        check(va,VA_FOURCC_NV12,VA_RT_FORMAT_YUV420,w);
        check(va,VA_FOURCC_P010,VA_RT_FORMAT_YUV420_10,w);
    }
    VA(vaTerminate(va));
    close(fd);
    puts("Independent writable NV12/P010 snapshots, reuse, teardown and upload verified");
}
