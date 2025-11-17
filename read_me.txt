# Mini Virtual File System (VFS)

This project is a **Mini Virtual File System** implemented in C as part of an Operating Systems course.  
It simulates basic file system operations, including file creation, deletion, directory management, and data storage.

## Features

- File and directory creation/deletion
- Simple metadata handling (e.g., file size, type)
- Block allocation simulation
- Command-line interface for interacting with the VFS

## Project Files

- `mkfs_adder.c` – Utility for creating or initializing the file system.  
- `builder.c` – Main program for building and managing files and directories within the VFS.

## Requirements

- GCC or compatible C compiler
- Unix/Linux environment or Windows with WSL

## Compilation

Compile each C program using GCC:

```bash
gcc mkfs_adder.c -o mkfs_adder
gcc builder.c -o builder
