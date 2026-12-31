# Trained models

The `vision` package finds skies, subjects, people, objects and depth with small trained models. They run on the CPU, on this computer, through [ONNX Runtime](https://onnxruntime.ai) (MIT). No photo leaves the computer. Where ONNX Runtime comes with [OpenVINO](https://docs.openvino.ai) (Apache-2.0), as on Linux with Nix, that runs the models for skies, objects and depth, two to five times as fast and with the same results.

`flake.nix` downloads each file once, by its hash, and names their folder in `REDROOM_MODELS`. The development shell, `nix run .#dev` and the packaged app set that variable. Without it, or without a file in it, the engine's own methods in `engine/select.blood` and `engine/depth.blood` do the work, except for people, which only the models find. To run Redroom without Nix, download the files below, name them as in the first column, and set the variable to their folder.

| File | Finds | Model | License | Size |
| --- | --- | --- | --- | --- |
| `subject.onnx` | Subject and background | [BiRefNet lite](https://github.com/ZhengPeng7/BiRefNet) | MIT | 180.8 MB |
| `sky.onnx` | The shape of the sky | [Sky Segmentation](https://github.com/xiongzhu666/Sky-Segmentation-and-Post-processing), 16-bit | MIT | 88.1 MB |
| `scene.onnx` | Whether that is sky at all, and where people are | [PP-MobileSeg base](https://github.com/PaddlePaddle/PaddleSeg) | Apache-2.0 | 24.1 MB |
| `object-view.onnx`, `object.onnx` | The object in a rectangle | [MobileSAM](https://github.com/ChaoningZhang/MobileSAM) | Apache-2.0 | 28.2 and 16.5 MB |
| `depth.onnx` | How far away things are, for the lens blur | [Depth Anything V2 small](https://github.com/DepthAnything/Depth-Anything-V2), 16-bit | Apache-2.0 | 49.6 MB |
| `person.onnx` | Skin, hair and clothes | [MediaPipe selfie multiclass](https://ai.google.dev/edge/mediapipe/solutions/vision/image_segmenter) | Apache-2.0 | 16.5 MB |
| `faces.onnx` | Faces | [YuNet](https://github.com/opencv/opencv_zoo/tree/main/models/face_detection_yunet) | MIT | 0.2 MB |
| `face.onnx` | Eyes, eyebrows and lips | [MediaPipe face landmarks](https://ai.google.dev/edge/mediapipe/solutions/vision/face_landmarker) | Apache-2.0 | 4.9 MB |

The licenses cover the code and the weights. `scene` learned from [ADE20K](https://groups.csail.mit.edu/vision/datasets/ADE20K/), whose photos have terms of their own. They aren't part of the model.

## Sources

| File | Downloaded from | SHA-256 |
| --- | --- | --- |
| `subject.onnx` | [senty-au/BiRefNet_lite-ONNX-dynamic](https://huggingface.co/senty-au/BiRefNet_lite-ONNX-dynamic/blob/173d635935b93839608b9b9039da8d1d212471e9/onnx/model.onnx) | `1e0da42f0fde010e32e938bad388457ecefe35806fde9d923421997861ae9391` |
| `sky.onnx` | [voyagerfromeast/skyseg](https://huggingface.co/voyagerfromeast/skyseg/blob/d76f97cf68f049654f087d78d071dfd7505b2561/skyseg_fp16.onnx) | `74d87f4a69378a610a6be662f859c38cfbdfdd75ff74bbfc54842965ed6fc9f7` |
| `scene.onnx` | [srom5/pp-mobileseg-base-ade20k-onnx](https://huggingface.co/srom5/pp-mobileseg-base-ade20k-onnx/blob/3d2263fef56e6e9ad46292c76df5bde354ff9261/pp-mobileseg-base.onnx) | `7ce5e6dd5ca4496bab5b995dc14b6c5218d48f75c0abbb5c90093473614c033f` |
| `object-view.onnx` | [Acly/MobileSAM](https://huggingface.co/Acly/MobileSAM/blob/0d3b403339b4674a82493d5e97964dd78089ddc8/mobile_sam_image_encoder.onnx) | `580f5fb648ea1062c0aabc26217aed56921985f03f0cbbd852bba81d760cc749` |
| `object.onnx` | [Acly/MobileSAM](https://huggingface.co/Acly/MobileSAM/blob/0d3b403339b4674a82493d5e97964dd78089ddc8/sam_mask_decoder_single.onnx) | `93915fc7c993ab9d59ab8c9ccd3bce37f7509c81ab4150a74abd4d2abbd8570d` |
| `depth.onnx` | [onnx-community/depth-anything-v2-small](https://huggingface.co/onnx-community/depth-anything-v2-small/blob/4472b7362082ad9968fee890ca0f1e5aca36b93d/onnx/model_fp16.onnx) | `2df6223f206b5164e21f664ace61dabeb9bb6a49b8b5a3e00510b4807d0f5b04` |
| `faces.onnx` | [opencv/face_detection_yunet](https://huggingface.co/opencv/face_detection_yunet/blob/3cc26e7f1014a5ee5d74a42acee58bafc9d0a310/face_detection_yunet_2023mar.onnx) | `8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4` |
| `face.onnx` | [senty-au/face_landmarks_detector-ONNX](https://huggingface.co/senty-au/face_landmarks_detector-ONNX/blob/337d58218b5b1cc597ca3c67360880b920f6ce7b/onnx/model.onnx) | `7d6e82dee82a1dca5fbddb282b3cc74571833a530de317fc22ae325c3358beeb` |
| `person.onnx` | [senty-au/selfie_multiclass_256x256-ONNX](https://huggingface.co/senty-au/selfie_multiclass_256x256-ONNX/blob/6db8421a7150ac20558f2c24675078eb3a1a04d0/onnx/model.onnx) | `35ec1ecd9ee7f85073c99c00020b7f6751b69506eeacf683bc8665f6117f85b0` |

## Adding one

Use a model only if the license of its weights, read at their source, allows commercial use. Take an ONNX file, not a pickle, since loading a pickle runs code. Pin the revision and the hash in `flake.nix`, and add a line to both tables.
