#include "face_db.h"

#include <math.h>
#include <string.h>
#include "nvs.h"
#include "nvs_flash.h"

static bool nvs_ready(void)
{
    esp_err_t err = nvs_flash_init();  // the partition labelled "nvs" = the lab's own (partitions.csv)
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase_partition("nvs");
        err = nvs_flash_init();
    }
    return err == ESP_OK;
}

bool face_db_load(face_db_t *db)
{
    memset(db, 0, sizeof(*db));
    nvs_handle_t h;
    if (!nvs_ready() || nvs_open("faces", NVS_READONLY, &h) != ESP_OK) return true;  // nothing stored yet
    size_t len = sizeof(*db);
    esp_err_t e = nvs_get_blob(h, "db", db, &len);
    nvs_close(h);
    if (e != ESP_OK || len != sizeof(*db) || db->count > FACE_MAX_PEOPLE) memset(db, 0, sizeof(*db));
    return true;
}

bool face_db_save(const face_db_t *db)
{
    nvs_handle_t h;
    if (!nvs_ready() || nvs_open("faces", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, "db", db, sizeof(*db)) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

bool face_db_clear(void)
{
    nvs_handle_t h;
    if (!nvs_ready() || nvs_open("faces", NVS_READWRITE, &h) != ESP_OK) return false;
    nvs_erase_all(h);
    bool ok = nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

void face_normalize(float *v)
{
    double s = 0;
    for (int i = 0; i < FACE_DIM; i++) s += (double)v[i] * v[i];
    float n = (float)sqrt(s);
    if (n > 1e-9f) {
        for (int i = 0; i < FACE_DIM; i++) v[i] /= n;
    }
}

float face_cosine(const float *a, const float *b)
{
    float s = 0;
    for (int i = 0; i < FACE_DIM; i++) s += a[i] * b[i];
    return s;
}

int face_db_match(const face_db_t *db, const float *emb, float threshold, float *sim)
{
    int best = -1;
    float bs = -2;
    for (int i = 0; i < db->count; i++) {
        float s = face_cosine(emb, db->people[i].emb);
        if (s > bs) {
            bs = s;
            best = i;
        }
    }
    if (sim) *sim = bs;
    return bs >= threshold ? best : -1;
}

void face_person_add(face_person_t *p, const float *sum, int n)
{
    for (int i = 0; i < FACE_DIM; i++) p->emb[i] = p->emb[i] * p->samples + sum[i];
    face_normalize(p->emb);
    p->samples = p->samples + n > UINT16_MAX ? UINT16_MAX : p->samples + n;
}

int face_db_merge_similar(face_db_t *db, float threshold)
{
    int removed = 0;
    for (bool again = true; again;) {
        again = false;
        for (int i = 0; i < db->count && !again; i++) {
            for (int j = i + 1; j < db->count && !again; j++) {
                if (face_cosine(db->people[i].emb, db->people[j].emb) < threshold) continue;
                float sum[FACE_DIM];
                for (int k = 0; k < FACE_DIM; k++) sum[k] = db->people[j].emb[k] * db->people[j].samples;
                face_person_add(&db->people[i], sum, db->people[j].samples);
                memmove(&db->people[j], &db->people[j + 1], (db->count - j - 1) * sizeof(db->people[0]));
                db->count--;
                removed++;
                again = true;  // the merged profile moved: compare everything again
            }
        }
    }
    return removed;
}
