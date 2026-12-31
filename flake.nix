{
  description = "Photo library and raw developer";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    blood-nix = {
      url = "github:grisetio/blood-nix";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs = {
    self,
    nixpkgs,
    blood-nix,
  }: let
    inherit (nixpkgs) lib;
    version = lib.head (builtins.match ".*\n    version: \"([^\"]+)\".*" (builtins.readFile ./app/package.blood));
    forAllSystems = lib.genAttrs (builtins.attrNames blood-nix.packages);

    # What a build or shell needs to compile Blood's `ui` package, `codec` and `vision`.
    toolchain = system: let
      pkgs = nixpkgs.legacyPackages.${system};
      # This snapshot opens the Sony A7 V and Nikon's high-efficiency files, which 0.22 doesn't. With
      # zlib and libjpeg, LibRaw also opens DNG files with compressed floats or lossy pixels.
      libraw = pkgs.libraw.overrideAttrs (previous: {
        version = "0.23.0-unstable-2026-12-29";
        src = pkgs.fetchFromGitHub {
          owner = "LibRaw";
          repo = "LibRaw";
          rev = "b2065d21f2fa40c732d7b2eccb04ddf097366659";
          hash = "sha256-jspx6HHKXYhxXrlhMEllkom64Cif2b2qhwU4yLNjHd0=";
        };
        # The snapshot has the fixes that nixpkgs adds to 0.22.
        patches = [];
        buildInputs = (previous.buildInputs or []) ++ [pkgs.zlib pkgs.libjpeg];
        # Faster decoders, which LibRaw's own ones back up.
        postPatch =
          (previous.postPatch or "")
          + ''
            cp ${./codec/libraw/fast_decoders.h} src/decoders/fast_decoders.h
            substituteInPlace internal/libraw_internal_funcs.h \
              --replace-fail "void        samsung3v2_load_raw();" "void        samsung3v2_load_raw(); struct fast_decoders;"
            substituteInPlace src/decoders/unpack.cpp \
              --replace-fail '#include "../../internal/libraw_cxx_defs.h"' '#include "../../internal/libraw_cxx_defs.h"
            #include "fast_decoders.h"' \
              --replace-fail "(this->*load_raw)();" "if (!fast_decoders{*this}.load()) (this->*load_raw)();"
          '';
      });
      codecLibraries = [libraw] ++ (with pkgs; [lcms2 lensfun libheif libjpeg libjxl libwebp onnxruntime zlib]);
      uiLibraries = with pkgs; [
        fontconfig
        freetype
        harfbuzz
        libxcb
        libxkbcommon
        wayland
        blood-nix.packages.${system}.blood-ui
      ];
      nativeLibraries = uiLibraries ++ codecLibraries;
      headers = map (library: "${lib.getDev library}/include") nativeLibraries;

      # Blood only lets a fetched package read system headers that sit beside the
      # compiler (anomalyco/blood#1775), so copy the ones the packages need there.
      clang = (blood-nix.lib.${system}.selectBlood {src = ./.;}).cc.overrideAttrs (previous: {
        postFixup =
          previous.postFixup
          + ''
            for headers in ${toString headers}; do
              cp -rL --no-preserve=mode "$headers"/. "$out/include/"
            done
            cp -r "$out"/include/freetype2/. "$out"/include/harfbuzz/. "$out/include/"
          '';
      });
    in
      if pkgs.stdenv.hostPlatform.isLinux
      then {
        # Library outputs only: the `dev` outputs would add refused header paths.
        buildInputs = map lib.getLib nativeLibraries;
        BLOOD_CC = "${clang}/bin/clang";
        REDROOM_MODELS = models pkgs;
      }
      else {
        buildInputs = codecLibraries;
        REDROOM_MODELS = models pkgs;
      };

    # The trained models that find skies, subjects, people and objects, and tell depth. docs/models.md has their sources,
    # licenses and sizes.
    models = pkgs: let
      model = name: repository: revision: file: hash: {
        name = "${name}.onnx";
        path = pkgs.fetchurl {
          name = "${name}.onnx";
          url = "https://huggingface.co/${repository}/resolve/${revision}/${file}";
          inherit hash;
        };
      };
    in
      pkgs.linkFarm "redroom-models" [
        (model "subject" "senty-au/BiRefNet_lite-ONNX-dynamic" "173d635935b93839608b9b9039da8d1d212471e9" "onnx/model.onnx" "sha256-Hg2kLw/eAQ4y6Ti604hFfs7+NYBv3p2SNCGZeGGuk5E=")
        (model "sky" "voyagerfromeast/skyseg" "d76f97cf68f049654f087d78d071dfd7505b2561" "skyseg_fp16.onnx" "sha256-dNh/Smk3imEKa+Zi+FnDjPvf3XX/dLv8VIQpZe1vyfc=")
        (model "scene" "srom5/pp-mobileseg-base-ade20k-onnx" "3d2263fef56e6e9ad46292c76df5bde354ff9261" "pp-mobileseg-base.onnx" "sha256-fOXm3VykSWurW5ldwUtsUhjUj3XAq7tckAk0c2FMAz8=")
        (model "object-view" "Acly/MobileSAM" "0d3b403339b4674a82493d5e97964dd78089ddc8" "mobile_sam_image_encoder.onnx" "sha256-WA9ftkjqEGLAqrwmIXrtVpIZhfA/DLvYUruoHXYMx0k=")
        (model "object" "Acly/MobileSAM" "0d3b403339b4674a82493d5e97964dd78089ddc8" "sam_mask_decoder_single.onnx" "sha256-k5Ffx8mTq51Zq4yczTvON/dQnIGrQVCnSr1NKrvYVw0=")
        (model "depth" "onnx-community/depth-anything-v2-small" "4472b7362082ad9968fee890ca0f1e5aca36b93d" "onnx/model_fp16.onnx" "sha256-LfYiPyBrUWTiH2ZKzmHavrm7akm4taPgBRC0gH0PWwQ=")
        (model "faces" "opencv/face_detection_yunet" "3cc26e7f1014a5ee5d74a42acee58bafc9d0a310" "face_detection_yunet_2023mar.onnx" "sha256-jyOD5N08+7RVPqhxgQf8BCMhDclk+fQoBgSATtJVL6Q=")
        (model "face" "senty-au/face_landmarks_detector-ONNX" "337d58218b5b1cc597ca3c67360880b920f6ce7b" "onnx/model.onnx" "sha256-fW6C3ugqHcpfvdsoKzzHRXGDOlMN4xf8Iq4yXDNYvus=")
        (model "person" "senty-au/selfie_multiclass_256x256-ONNX" "6db8421a7150ac20558f2c24675078eb3a1a04d0" "onnx/model.onnx" "sha256-NewezZ7n+FBzyZwAAgt/Z1G2lQburPaDvIZl9hF/hbA=")
      ];

    # Draws `sans-serif` as Inter and `monospace` as Geist Mono on Linux.
    fontsConf = pkgs:
      pkgs.writeText "redroom-fonts.conf" ''
        <?xml version="1.0"?>
        <!DOCTYPE fontconfig SYSTEM "fonts.dtd">
        <fontconfig>
          <include ignore_missing="yes">/etc/fonts/fonts.conf</include>
          <dir>${pkgs.inter}/share/fonts</dir>
          <dir>${pkgs.geist-font}/share/fonts</dir>
          <match target="pattern">
            <test qual="any" name="family"><string>sans-serif</string></test>
            <edit name="family" mode="prepend_first" binding="strong"><string>Inter</string></edit>
          </match>
          <match target="pattern">
            <test qual="any" name="family"><string>monospace</string></test>
            <edit name="family" mode="prepend_first" binding="strong"><string>Geist Mono</string></edit>
          </match>
        </fontconfig>
      '';
  in {
    packages = forAllSystems (system: let
      pkgs = nixpkgs.legacyPackages.${system};
    in {
      default = blood-nix.lib.${system}.buildBloodPackage ({
          pname = "redroom";
          inherit version;
          src = ./.;
          entry = "redroom.main";
          doLint = true;
          meta = {
            mainProgram = "redroom";
            license = lib.licenses.gpl3Plus;
          };
        }
        // lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
          nativeBuildInputs = [pkgs.makeWrapper];
          postFixup = ''
            for program in "$out"/bin/*; do
              wrapProgram "$program" \
                --set-default FONTCONFIG_FILE ${fontsConf pkgs} \
                --set-default REDROOM_MODELS ${models pkgs} \
                --prefix PATH : ${lib.makeBinPath [pkgs.curl]}
            done
          '';
        }
        // toolchain system);
    });

    checks = forAllSystems (system: {inherit (self.packages.${system}) default;});

    apps = forAllSystems (system: let
      pkgs = nixpkgs.legacyPackages.${system};
      # Runs `text` from the root of the checkout, in the development shell.
      command = name: description: runtimeInputs: text: {
        type = "app";
        program = lib.getExe (pkgs.writeShellApplication {
          name = "redroom-${name}";
          inherit runtimeInputs;
          text = ''
            if [ ! -f workspace.blood ]; then
              echo "Run this from the root of the redroom checkout." >&2
              exit 1
            fi
            if [ -z "''${REDROOM_DEV_SHELL:-}" ]; then
              export REDROOM_DEV_SHELL=1
              exec nix develop --command "$0" "$@"
            fi
            ${text}
          '';
        });
        meta.description = description;
      };
    in {
      dev = command "dev" "Open Redroom and rebuild it on every save" [pkgs.fswatch] (builtins.readFile ./dev.sh);
      build = command "build" "Build Redroom into result/redroom" [] ''
        mkdir -p result
        exec blood build redroom.main -o result/redroom "$@"
      '';
      test = command "test" "Run the tests" [] ''exec blood test "$@"'';
      lint = command "lint" "Check for mistakes and dead code" [] ''exec blood lint "$@"'';
      check = command "check" "Check types, lints and tests" [] ''
        blood check
        blood lint
        blood test
      '';
    });

    devShells = forAllSystems (system: let
      pkgs = nixpkgs.legacyPackages.${system};
    in {
      default = blood-nix.lib.${system}.mkDevShell ({src = ./.;}
        // toolchain system
        // lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
          FONTCONFIG_FILE = fontsConf pkgs;
        });
    });

    formatter = forAllSystems (system: blood-nix.formatter.${system});
  };
}
