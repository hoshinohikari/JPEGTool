import json
import os

from conan import ConanFile
from conan.tools.cmake import CMakeConfigDeps, CMakeToolchain, cmake_layout
from conan.tools.env import VirtualBuildEnv, VirtualRunEnv
from conan.tools.files import save


class JPEGToolConan(ConanFile):
    name = "jpegtool"
    version = "1.1.0"
    settings = "os", "arch", "compiler", "build_type"
    options = {"with_tests": [True, False]}
    default_options = {
        "with_tests": False,
        "libjpeg-turbo/*:libjpeg7_compatibility": False,
        "libjpeg-turbo/*:libjpeg8_compatibility": False,
    }

    def requirements(self):
        self.requires("libjpeg-turbo/3.2.0")
        self.requires("eigen/5.0.1")
        self.requires("lcms/2.19.1")
        self.requires("pugixml/1.16")
        self.requires("argparse/3.2")
        self.requires("glaze/9.1.0")
        self.requires("spdlog/1.17.0")
        if self.options.with_tests:
            self.requires("gtest/1.18.0")

    def layout(self):
        cmake_layout(self)

    def generate(self):
        deps = CMakeConfigDeps(self)
        # Conan Center names this package "lcms"; the project uses the
        # upstream CMake name and target provided by the vcpkg port.
        deps.set_property("lcms", "cmake_file_name", "lcms2")
        deps.set_property("lcms", "cmake_target_name", "lcms2::lcms2")
        deps.generate()

        toolchain = CMakeToolchain(self)
        toolchain.cache_variables["JPEGTOOL_BUILD_TESTS"] = bool(
            self.options.with_tests
        )
        toolchain.generate()

        VirtualBuildEnv(self).generate()
        VirtualRunEnv(self).generate()

        # Keep the runtime package roots and versions from this exact install
        # for portable packaging, including static and header-only licenses.
        packages = []
        for requirement, dependency in self.dependencies.host.items():
            if not dependency.package_folder:
                continue
            packages.append({
                "name": str(dependency.ref.name),
                "version": str(dependency.ref.version),
                "package_folder": dependency.package_folder,
            })
        save(self, os.path.join(self.generators_folder,
                                "jpegtool-conan-packages.json"),
             json.dumps({"build_type": str(self.settings.build_type),
                         "packages": packages}, indent=2))
