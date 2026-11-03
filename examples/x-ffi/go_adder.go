package main

import (
    "fmt"
    "os"
    "strconv"
)

func main() {
    if len(os.Args) < 4 { return }
    a, _ := strconv.ParseInt(os.Args[2], 10, 64)
    b, _ := strconv.ParseInt(os.Args[3], 10, 64)
    fmt.Println(a + b)
}
