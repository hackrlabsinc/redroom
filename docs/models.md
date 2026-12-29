# Trained models

The `vision` package finds skies and subjects with small trained models. They run on the CPU, on this computer, through [ONNX Runtime](https://onnxruntime.ai) (MIT). No photo leaves the computer.

`flake.nix` downloads each file once, by its hash, and names their folder in `REDROOM_MODELS`. The development shell, `nix run .#dev` and the packaged app set that variable. Without it, or without a file in it, the engine's own methods in `engine/select.blood` do the work. To run Redroom without Nix, download the files below, name them as in the first column, and set the variable to their folder.

| File | Finds | Model | License | Size |
| --- | --- | --- | --- | --- |
| `subject.onnx` | Subject and background | [BiRefNet lite](https://github.com/ZhengPeng7/BiRefNet) | MIT | 180.8 MB |
| `sky.onnx` | The shape of the sky | [Sky Segmentation](https://github.com/xiongzhu666/Sky-Segmentation-and-Post-processing), 16-bit | MIT | 88.1 MB |
| `scene.onnx` | Whether that is sky at all | [PP-MobileSeg base](https://github.com/PaddlePaddle/PaddleSeg) | Apache-2.0 | 24.1 MB |

The licenses cover the code and the weights. `scene` learned from [ADE20K](https://groups.csail.mit.edu/vision/datasets/ADE20K/), whose photos have terms of their own. They aren't part of the model.

## Sources

| File | Downloaded from | SHA-256 |
| --- | --- | --- |
| `subject.onnx` | [senty-au/BiRefNet_lite-ONNX-dynamic](https://huggingface.co/senty-au/BiRefNet_lite-ONNX-dynamic/blob/173d635935b93839608b9b9039da8d1d212471e9/onnx/model.onnx) | `1e0da42f0fde010e32e938bad388457ecefe35806fde9d923421997861ae9391` |
| `sky.onnx` | [voyagerfromeast/skyseg](https://huggingface.co/voyagerfromeast/skyseg/blob/d76f97cf68f049654f087d78d071dfd7505b2561/skyseg_fp16.onnx) | `74d87f4a69378a610a6be662f859c38cfbdfdd75ff74bbfc54842965ed6fc9f7` |
| `scene.onnx` | [srom5/pp-mobileseg-base-ade20k-onnx](https://huggingface.co/srom5/pp-mobileseg-base-ade20k-onnx/blob/3d2263fef56e6e9ad46292c76df5bde354ff9261/pp-mobileseg-base.onnx) | `7ce5e6dd5ca4496bab5b995dc14b6c5218d48f75c0abbb5c90093473614c033f` |

## Adding one

Use a model only if the license of its weights, read at their source, allows commercial use. Take an ONNX file, not a pickle, since loading a pickle runs code. Pin the revision and the hash in `flake.nix`, and add a line to both tables.
