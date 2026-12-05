#include "kvazaar.h"
#include "tile_core.h"
#include <stdlib.h>

struct tile_policy { int qp, full, prim, transfer, matrix, chroma; };
/* Caller serializes the whole encoder_open/encoder_close interval. */
static bool tile_compress(const kvz_api *api, kvz_picture *pic,
    const struct tile_policy *policy, uint8_t **bytes, size_t *length)
{
    kvz_config *cfg = api->config_alloc();
    kvz_encoder *enc = NULL;
    kvz_data_chunk *chunks = NULL;
    uint32_t size = 0;
    bool ok = false;
    *bytes = NULL;
    *length = 0;
    if (!cfg || !api->config_init(cfg) ) goto done;
    cfg->enable_logging_output = 0;
    if (!api->config_parse(cfg,"preset","ultrafast") ||
        !api->config_parse(cfg,"gop","0")) goto done;
    cfg->width = pic->width;
    cfg->height = pic->height;
    cfg->intra_period = 1;
    cfg->vps_period = 0;
    cfg->threads = 4;
    cfg->owf = 0;
    cfg->wpp = 1;
    cfg->qp = policy->qp;
    cfg->set_qp_in_cu = 1; /* keep PPS init_qp fixed across adaptive tile QPs */
    cfg->vui.fullrange = policy->full;
    cfg->vui.colorprim = policy->prim;
    cfg->vui.transfer = policy->transfer;
    cfg->vui.colormatrix = policy->matrix;
    cfg->vui.chroma_loc = policy->chroma;
    enc = api->encoder_open(cfg);
    if (!enc || !api->encoder_encode(enc,pic,&chunks,&size,NULL,NULL,NULL)) goto done;
    if (!chunks && !api->encoder_encode(enc,NULL,&chunks,&size,NULL,NULL,NULL)) goto done;
    if (!chunks || !size || size > tile_stream_limit || !(*bytes = malloc(size))) goto done;
    for (kvz_data_chunk *c = chunks; c; c = c->next) {
        if (c->len > sizeof c->data || c->len > size - *length) goto done;
        memcpy(*bytes + *length,c->data,c->len);
        *length += c->len;
    }
    ok = *length == size;
done:
    if (!ok) { free(*bytes); *bytes = NULL; *length = 0; }
    if (chunks) api->chunk_free(chunks);
    if (enc) api->encoder_close(enc);
    if (cfg) api->config_destroy(cfg);
    return ok;
}
