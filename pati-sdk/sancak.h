#ifndef SANCAK_SDK_H
#define SANCAK_SDK_H

__attribute__((import_module("sancak"), import_name("log")))
void sancak_log(int code);

__attribute__((import_module("sancak"), import_name("gpio_write")))
void sancak_gpio_write(int pin, int value);

#endif
