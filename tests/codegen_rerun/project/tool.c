/* Stands in for the rexglue tool: "tool codegen <manifest> --depfile <file>". Writes the stamp and
 * the depfile, leaves sources.cmake and shaders.cmake alone as a run without changes does, adds a
 * line to runs.txt in the working folder. */
#include <stdio.h>
#include <string.h>

static FILE* Open(const char* path, const char* mode) {
  FILE* file = fopen(path, mode);
  if (!file) {
    perror(path);
  }
  return file;
}

int main(int argc, char** argv) {
  FILE* file;
  const char* folder;
  if (argc < 5) {
    return 64;
  }
  if (!(file = Open("runs.txt", "a"))) {
    return 1;
  }
  fputs(TOOL_REVISION "\n", file);
  fclose(file);
  if (!(file = Open(argv[4], "w"))) {
    return 1;
  }
  /* The depfile is in the build folder, which holds the working folder. */
  folder = strrchr(argv[4], '/');
  fprintf(file, "%.*s/work/generated/codegen.build.stamp: %s\n",
          folder ? (int)(folder - argv[4]) : 0, argv[4], argv[2]);
  fclose(file);
  if (!(file = Open("generated/codegen.build.stamp", "w"))) {
    return 1;
  }
  fputs("same\n", file);
  fclose(file);
  return 0;
}
