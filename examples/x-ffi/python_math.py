import sys

def add(a, b):
    return int(a) + int(b)

def echo(value):
    return value

if __name__ == "__main__":
    if len(sys.argv) > 1:
        name = sys.argv[1]
        args = sys.argv[2:]
        if name == "add":
            print(add(*args))
