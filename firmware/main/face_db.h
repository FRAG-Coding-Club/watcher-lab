// Enrolled faces: name + unit-length 128-d embedding (mean of several captures), in the lab's own
// NVS partition ("nvs", namespace "faces"). Never touches nvsfactory.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define FACE_DIM 128
#define FACE_MAX_PEOPLE 8
#define FACE_NAME_LEN 24

typedef struct {
    char name[FACE_NAME_LEN];
    float emb[FACE_DIM];
    uint16_t samples;
} face_person_t;

typedef struct {
    uint8_t count;
    face_person_t people[FACE_MAX_PEOPLE];
} face_db_t;

bool face_db_load(face_db_t *db);   // empty db if nothing stored
bool face_db_save(const face_db_t *db);
bool face_db_clear(void);
void face_normalize(float *v);
float face_cosine(const float *a, const float *b);  // inputs unit length -> dot product
// Best match: returns index or -1 when below threshold; *sim gets the best similarity anyway.
int face_db_match(const face_db_t *db, const float *emb, float threshold, float *sim);
// Two profiles at or above this cosine are taken to be one person: enrolling a face that is already known
// (name "auto") adds to that profile, and face.db merge folds such pairs together. Six enrolments of one
// person on 2026-11-20 were 0.63-0.92 apart; different people under MobileFaceNet are usually below ~0.4.
#define FACE_SAME_PERSON 0.55f
// Folds `n` captures whose embeddings add up to `sum` (unit vectors) into p, weighted by sample counts.
void face_person_add(face_person_t *p, const float *sum, int n);
// Merges every pair of profiles at or above `threshold` into the earlier one; returns profiles removed.
int face_db_merge_similar(face_db_t *db, float threshold);
