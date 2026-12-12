#include <cstdio>

int main(int argc, char** argv) {
    (void)argv;
    if (argc < 2) {
        std::fprintf(stderr, "usage: rift <input.jar|class> [options]\n");
        return 2;
    }
    return 0;
}
