JPEGTool 1.1.0 — Windows x64 portable build

Requirements
------------
Windows x64 and a CPU that supports AVX2. Keep jpegtool.exe and the DLL files
in this directory together. No Python, vcpkg installation, or Visual Studio
development environment is needed to run the tool.

Examples (PowerShell)
---------------------
.\jpegtool.exe photo.jpg --info
.\jpegtool.exe first.jpg --compare second.jpg --json
.\jpegtool.exe photo.jpg --optimize -o optimized.jpg
.\jpegtool.exe photo.jpg --rotate 90 -o rotated.jpg
.\jpegtool.exe photo.jpg --subsampling 420 -o photo_420.jpg

Generated JPEGs are read back and verified by default before they are
published. Use --no-verify only when you explicitly want to skip that check.
The tool never overwrites the input file. Existing output files are protected
unless --overwrite is supplied.

Exit codes: 0 success; 2 invalid arguments; 3 unsupported or damaged JPEG;
4 direction transform cannot be performed without cropping; 5 file or
resource error; 6 encoding or verification failure.

Third-party and Microsoft runtime notices are in licenses/; the dependency
scan and bundled runtime list are in DEPENDENCIES.md.
