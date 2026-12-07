#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
// #include "hashmap/hashMap.h"
#include "hashmap/hashing.h"

#define HASHMAP_SIZE 1000000

struct request {
    uint32_t real_time;
    uint64_t obj_id;
    uint32_t key_size:8;
    uint32_t val_size:24;
    uint32_t op:8;
    uint32_t ttl:24;
};

typedef enum {
    op_get = 0,
    op_gets,
    op_set,
    op_add,
    op_cas,
    op_replace,
    op_append,
    op_prepend,
    op_delete,
    op_incr,
    op_decr,
    op_failed,
    op_invalid
} op_e;

static const char *op_names[op_invalid + 1] = {"get", "gets", "set", "add",
        "cas", "replace", "append", "prepend", "delete", "incr", "decr",
        "cache_miss", "invalid"};

void printInfo(struct request tmp);
void readTrace(char *file, int linenum);
int convertTrace(const char *source_file, const char *dest_file);

void readTrace(char *file, int linenum)
{
    struct request tmp;
    FILE *fp = fopen(file, "r");

    if (!fp) {
        fprintf(stderr, "File opening failed!\n");
        // return EXIT_FAILURE;
    }

    uint32_t rtime, kvsize, opttl;
    uint64_t oid;

    for(int i = 0; i < linenum && !feof(fp); i ++) {
        fread(&rtime, 1, sizeof(rtime), fp);
        fread(&oid, 1, sizeof(oid), fp);
        fread(&kvsize, 1, sizeof(kvsize), fp);
        fread(&opttl, 1, sizeof(opttl), fp);

        tmp.real_time = rtime;
        tmp.obj_id = oid;
        tmp.key_size = (kvsize >> 22) & (0x00000400 - 1);
        tmp.val_size = kvsize & (0x00400000 - 1);
        tmp.op = (opttl >> 24u) & (0x00000100 - 1);
        tmp.ttl = opttl & (0x01000000 - 1);

        printInfo(tmp);
    }

    // if(linenum != 0) {
    //     for(int i = 0; i < linenum && !feof(fp); i ++) {
    //         fread(&tmp, 1, sizeof(tmp), fp);
    //         tmp.op = tmp.op & (0x00000100 - 1);
    //         printInfo(tmp);
    //     }
    // } else {
    //     while(!feof(fp)) {
    //         fread(&tmp, 1, sizeof(tmp), fp);
    //         tmp.op = tmp.op & (0x00000100 - 1);
    //         printInfo(tmp);
    //     }
    // }

    fclose(fp);
}

int convertTrace(const char *source_file, const char *dest_file)
{
    uint32_t rtime, kvsize, ksize, vsize, opttl, op, ttl;
    uint64_t oid;
    HashMap *hm;
    char line[1000], *p;
    size_t number = 1;

    hm =  create_hash_map();

    FILE *fin = fopen(source_file, "r");
    if (!fin) {
        perror(source_file);
        destroy_hash_map(hm);
        return EXIT_FAILURE;
    }
    FILE *fout = fopen(dest_file, "wb");
    if (!fout) {
        perror(dest_file);
        fclose(fin);
        destroy_hash_map(hm);
        return EXIT_FAILURE;
    }

    size_t tmp = 0;

    while(fgets(line, sizeof(line), fin) != NULL) {
        // fgets(line, sizeof(line), fin);
        p = strtok(line, ",");  // timestamp
        rtime = atoi(p);
        // printf("realtime = %s =  %u\n", p, rtime);
        p = strtok(NULL, ",");  // anonymized key
        oid = get(hm, p);
        if(oid == -1) {
            put(hm, p, number);
            oid = number++;
        }
        // printf("key size = %s =  %u\n", p, oid);
        p = strtok(NULL, ",");  // key size
        ksize = atoi(p);
        // printf("key size = %s =  %u\n", p, ksize);
        p = strtok(NULL, ",");  // value size
        vsize = atoi(p);
        // printf("value size = %s =  %u\n", p, vsize);
        p = strtok(NULL, ",");  // client id
        p = strtok(NULL, ",");  // value size
        for(int i = 0; i < op_invalid; i ++) {
            if(!strcmp(p, op_names[i]) ){
                op = i + 1;
                break;
            }
        }
        // printf("operation = %s =  %u\n", p, op);
        p = strtok(NULL, ",");  // ttl
        ttl = atoi(p);
        // printf("TTL = %s = %u\n", p, op);

        kvsize = opttl = 0;
        kvsize = (ksize & (0x00000400 - 1)) << 22;
        // printf("kvsize = %x\n", kvsize);
        kvsize = kvsize | (vsize & (0x00400000 - 1)); 
        // printf("kvsize = %x\n", kvsize);

        opttl = (op & (0x00000100 - 1)) << 24u;
        opttl = opttl | (ttl & (0x01000000 - 1));

        fwrite(&rtime, sizeof(rtime), 1, fout);
        fwrite(&oid, sizeof(oid), 1, fout);
        fwrite(&kvsize, sizeof(kvsize), 1, fout);
        fwrite(&opttl, sizeof(opttl), 1, fout);
        tmp ++;
        if(tmp % 10000000 == 0) {
            printf("processing line %d\n", tmp);
        }
    }

    destroy_hash_map(hm);
    fclose(fin);
    fclose(fout);
    return EXIT_SUCCESS;
}

void printInfo(struct request tmp)
{
    printf("real_time = %u, object_id = %x, key_size = %u, val_size = %u, operation = %u, ttl = %u\n",
        tmp.real_time, tmp.obj_id, tmp.key_size, tmp.val_size, tmp.op, tmp.ttl);
}

static void
usage(const char *program)
{
    fprintf(stderr, "Usage: %s [--input-dir DIR] [--output-dir DIR] [--cluster ID]\n",
            program);
}

static int
convert_cluster(int cluster, const char *input_dir, const char *output_dir)
{
    char source[4096], dest[4096];
    int n = snprintf(source, sizeof(source), "%s/cluster%d.sort", input_dir, cluster);
    if (n < 0 || (size_t)n >= sizeof(source)) {
        fprintf(stderr, "Input path is too long\n");
        return EXIT_FAILURE;
    }
    n = snprintf(dest, sizeof(dest), "%s/cluster%d.bin", output_dir, cluster);
    if (n < 0 || (size_t)n >= sizeof(dest)) {
        fprintf(stderr, "Output path is too long\n");
        return EXIT_FAILURE;
    }

    printf("Converting %s -> %s\n", source, dest);
    return convertTrace(source, dest);
}

int main(int argc, char *argv[])
{
    const char *input_dir = "/mnt/data/TwitterCacheTrace";
    const char *output_dir = "/data/segbin";
    int cluster = -1;
    int defaults[] = {40, 41, 49, 51};

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return EXIT_SUCCESS;
        } else if (strcmp(argv[i], "--input-dir") == 0 && i + 1 < argc) {
            input_dir = argv[++i];
        } else if (strcmp(argv[i], "--output-dir") == 0 && i + 1 < argc) {
            output_dir = argv[++i];
        } else if (strcmp(argv[i], "--cluster") == 0 && i + 1 < argc) {
            char *end;
            errno = 0;
            long value = strtol(argv[++i], &end, 10);
            if (errno || *end || value < 0 || value > INT_MAX) {
                usage(argv[0]);
                return EXIT_FAILURE;
            }
            cluster = (int)value;
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (cluster >= 0) {
        return convert_cluster(cluster, input_dir, output_dir);
    }
    for (size_t i = 0; i < sizeof(defaults) / sizeof(defaults[0]); i++) {
        if (convert_cluster(defaults[i], input_dir, output_dir) != EXIT_SUCCESS) {
            return EXIT_FAILURE;
        }
    }
    return EXIT_SUCCESS;
}
