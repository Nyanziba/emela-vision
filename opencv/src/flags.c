/* The functions of this Pome are in the library that `flags.sh` builds. Without its flags, the linker
 * would only name what it misses. */
#ifndef EMELA_OPENCV
#error EMELA_CC_ARGS lacks the flags of OpenCV. Set it to what `flags.sh opencv` prints (see the README).
#endif
