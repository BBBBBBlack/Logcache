#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hashUtil.h"
#include <stdint.h>

#define INITIAL_CAPACITY 1000000
#define LOAD_FACTOR 0.75
#define hash hashOpenSSL   // 使用哪个hash函数

// 哈希节点结构体
typedef struct hash_node {
    char *key;
    uint64_t value;
    struct hash_node *next;
} HashNode;

// 哈希表结构体
typedef struct {
    size_t capacity;
    size_t size;
    HashNode **buckets;
} HashMap;

void resize(HashMap *map);

// 创建哈希节点
HashNode* create_hash_node(char *key, uint64_t value) {
    HashNode *node = (HashNode*)malloc(sizeof(HashNode));
    if (node == NULL) {
        return NULL;
    }
    node->key = strdup(key);
    node->value = value;
    node->next = NULL;
    return node;
}

// 创建哈希表
HashMap* create_hash_map() {
    HashMap *map = (HashMap*)malloc(sizeof(HashMap));
    if (map == NULL) {
        return NULL;
    }
    map->capacity = INITIAL_CAPACITY;
    map->size = 0;
    map->buckets = (HashNode**)calloc(map->capacity, sizeof(HashNode*));
    if (map->buckets == NULL) {
        free(map);
        return NULL;
    }
    return map;
}

// 哈希函数
// unsigned int hash(const char *key, int capacity) {
//     unsigned int hash = 0;
//     while (*key) {
//         hash = (hash * 31) + (*key++);
//     }
//     return hash % capacity;
// }

// 插入键值对
void put(HashMap *map, char *key, uint64_t value) {
    unsigned long index = hash(key, map->capacity);
    HashNode *node = map->buckets[index];
    while (node != NULL) {
        if (strcmp(node->key, key) == 0) {
            node->value = value; // 如果键已存在，则更新值
            return;
        }
        node = node->next;
    }
    HashNode *new_node = create_hash_node(key, value);
    if (new_node == NULL) {
        return;
    }
    new_node->next = map->buckets[index];
    map->buckets[index] = new_node;
    map->size++;

    // 检查负载因子，如果超过了阈值，重新调整哈希表大小
    if ((double)map->size / map->capacity >= LOAD_FACTOR) {
        resize(map);
    }
}

// 获取键对应的值
uint64_t get(HashMap *map, char *key) {
    unsigned long index = hash(key, map->capacity);
    HashNode *node = map->buckets[index];
    while (node != NULL) {
        if (strcmp(node->key, key) == 0) {
            return node->value;
        }
        node = node->next;
    }
    return -1; // 如果找不到键，返回-1
}

// 重新调整哈希表大小
void resize(HashMap *map) {
    int old_capacity = map->capacity;
    map->capacity *= 2;
    HashNode **new_buckets = (HashNode**)calloc(map->capacity, sizeof(HashNode*));
    if (new_buckets == NULL) {
        return;
    }
    // 将所有节点重新插入新的哈希表
    for (int i = 0; i < old_capacity; i++) {
        HashNode *node = map->buckets[i];
        while (node != NULL) {
            HashNode *next = node->next;
            unsigned int index = hash(node->key, map->capacity);
            node->next = new_buckets[index];
            new_buckets[index] = node;
            node = next;
        }
    }
    free(map->buckets);
    map->buckets = new_buckets;
}

char** getKeys(HashMap *map) {
    char** keys;

    keys = (char**)calloc(map->size, sizeof(char*));

    int j = 0;
    for(int i = 0; i < map->capacity && j < map->size; i ++) {
        HashNode *node = map->buckets[i];
        while(node) {
            keys[j] = node->key;
            node = node->next;
            j ++;
        }
    }

    return keys;
}

uint64_t* getValues(HashMap *map) {
    uint64_t* values;

    values = (uint64_t*)calloc(map->size, sizeof(uint64_t));

    int j = 0;
    for(int i = 0; i < map->capacity && j < map->size; i ++) {
        HashNode *node = map->buckets[i];
        while(node) {
            values[j] = node->value;
            node = node->next;
            j ++;
        }
    }

    return values;
}

// 销毁哈希表
void destroy_hash_map(HashMap *map) {
    if (map == NULL) {
        return;
    }
    for (int i = 0; i < map->capacity; i++) {
        HashNode *node = map->buckets[i];
        while (node != NULL) {
            HashNode *temp = node;
            node = node->next;
            free(temp->key);
            free(temp);
        }
    }
    free(map->buckets);
    free(map);
}

// int main() {
//     HashMap *map = create_hash_map();
//     put(map, "apple", 5);
//     put(map, "banana", 10);
//     put(map, "orange", 15);
    
//     printf("apple: %d\n", get(map, "apple"));
//     printf("banana: %d\n", get(map, "banana"));
//     printf("orange: %d\n", get(map, "orange"));
//     printf("grape: %d\n", get(map, "grape"));
    
//     destroy_hash_map(map);
//     return 0;
// }