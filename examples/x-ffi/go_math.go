package main

/*
#include <stdint.h>
*/
import "C"

//export kirn_go_add
func kirn_go_add(a C.longlong, b C.longlong) C.longlong {
    return a + b
}

func main() {}
