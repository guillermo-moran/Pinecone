// SPDX-License-Identifier: GPL-2.0-or-later
// Low-level native kernel entry check using Kernarium's public embedding API.
#include <uml/emulator.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: kernel-smoke <vmlinux> [kernel arguments...]\n");
        return 2;
    }
    sigset_t blocked;
    if (sigemptyset(&blocked) || sigaddset(&blocked, SIGALRM) ||
        pthread_sigmask(SIG_BLOCK, &blocked, NULL)) return 2;
    FILE *file = fopen(argv[1], "rb");
    if (!file) { perror("kernel image"); return 2; }
    if (fseek(file, 0, SEEK_END)) { fclose(file); return 2; }
    long size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET)) { fclose(file); return 2; }
    void *image = malloc((size_t)size);
    if (!image) { fclose(file); return 2; }
    if (fread(image, 1, (size_t)size, file) != (size_t)size) {
        fclose(file); free(image); return 2;
    }
    fclose(file);
    struct uml_emulator_config config = {
        .abi_version = UML_EMULATOR_ABI_VERSION,
        .struct_size = sizeof(config),
        .kernel_image = image,
        .kernel_image_size = (size_t)size,
    };
    struct uml_emulator *emulator = NULL;
    int status = uml_emulator_create(&config, &emulator);
    free(image);
    if (status) {
        fprintf(stderr, "native kernel create returned %d\n", status);
        return 1;
    }
    struct uml_emulator_capabilities capabilities = {
        .abi_version = UML_EMULATOR_ABI_VERSION,
        .struct_size = sizeof(capabilities),
    };
    if (uml_emulator_get_capabilities(emulator, &capabilities) != 0 ||
        capabilities.userspace_execution != UML_EMULATOR_STATIC_GADGETS) {
        fprintf(stderr, "native kernel probe requires the gadget interpreter\n");
        uml_emulator_destroy(emulator);
        return 1;
    }
    // Keep argv[1] as the program name. Arguments after it belong to the kernel.
    status = uml_emulator_run(emulator, argc - 1, (const char *const *)(argv + 1), NULL);
    fprintf(stderr, "native kernel run returned %d\n", status);
    uml_emulator_destroy(emulator);
    return status == 0 ? 0 : 1;
}
