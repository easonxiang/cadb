# Homebrew formula for cadb (libcadb + the cadb CLI), intended for the
# weenas/homebrew-tap tap (pending creation; not yet published):
#   brew install weenas/tap/cadb
# This file is the source of truth; copy it to Formula/cadb.rb in the tap
# repository on every release. See README.md in this directory for the tap
# setup and the per-release update procedure. To try it before the tap
# exists:
#   brew install --build-from-source ./packaging/homebrew/cadb.rb
class Cadb < Formula
  desc "Lightweight ADB client in C11: connect, shell, transfer, install"
  homepage "https://cadb.weenas.com"
  url "https://github.com/weenas/cadb/archive/refs/tags/v0.4.1.tar.gz"
  sha256 "50c3cd2a528ed16b479a70343811cae5a9dcf5a328a16923dab1bf39dce357c5"
  license "MIT"
  head "https://github.com/weenas/cadb.git", branch: "main"

  depends_on "cmake" => :build
  depends_on "openssl@3"

  def install
    args = %W[
      -DBUILD_SHARED_LIBS=ON
      -DCADB_BUILD_CLI=ON
      -DCADB_BUILD_EXAMPLES=OFF
      -DCADB_BUILD_PAIRING=ON
      -DCADB_BUILD_TESTS=OFF
      -DCADB_ENABLE_INSTALL=ON
      -DOPENSSL_ROOT_DIR=#{Formula["openssl@3"].opt_prefix}
    ]
    system "cmake", "-S", ".", "-B", "build", *args, *std_cmake_args
    system "cmake", "--build", "build"
    system "cmake", "--install", "build"
  end

  test do
    assert_match "cadb #{version}", shell_output("#{bin}/cadb --version")
    assert_match "Usage: cadb", shell_output("#{bin}/cadb --help")
    (testpath/"test.c").write <<~C
      #include <cadb/cadb.h>
      #include <stdio.h>
      int main(void) {
        printf("%s\\n", cadb_version_string());
        return cadb_version_number() == 0u;
      }
    C
    system ENV.cc, "test.c", "-I#{include}", "-L#{lib}",
           "-Wl,-rpath,#{lib}", "-lcadb", "-o", "test"
    assert_match version.to_s, shell_output("./test")
  end
end
