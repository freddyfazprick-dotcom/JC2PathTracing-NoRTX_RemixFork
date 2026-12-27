// Plays a small D3D9 game with the fixed function pipeline and checks that the renderer adds traced light to its picture.
// The game draws a floor and a box with sunlight, but no shadow. The traced light has to add the shadow and nothing else.
// Usage: software_game_test.exe <path of the renderer's d3d9.dll> <picture to write (bmp)> [shader]
// With "shader", a vertex shader places and lights everything.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
  constexpr uint32_t kWidth = 640;
  constexpr uint32_t kHeight = 360;
  constexpr uint32_t kFrameCount = 90;
  constexpr DWORD kTimeLimitMs = 240000;

  struct Vec3 {
    float x, y, z;
  };

  struct Vertex {
    Vec3 position;
    Vec3 normal;
    float u, v;
  };

  struct Picture {
    std::vector<uint32_t> pixels = std::vector<uint32_t>(kWidth * kHeight);
  };

  struct Mesh {
    IDirect3DVertexBuffer9* vertices = nullptr;
    IDirect3DIndexBuffer9* indices = nullptr;
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
  };

  constexpr Vec3 kSunlightDirection = { 0.5f, -1.0f, 0.3f };

  Vec3 operator-(const Vec3& a, const Vec3& b) {
    return { a.x - b.x, a.y - b.y, a.z - b.z };
  }

  float dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
  }

  Vec3 cross(const Vec3& a, const Vec3& b) {
    return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
  }

  Vec3 normalize(const Vec3& a) {
    const float length = std::sqrt(dot(a, a));
    return { a.x / length, a.y / length, a.z / length };
  }

  D3DMATRIX multiply(const D3DMATRIX& a, const D3DMATRIX& b) {
    D3DMATRIX result = {};
    for (uint32_t row = 0; row < 4; row++) {
      for (uint32_t column = 0; column < 4; column++) {
        for (uint32_t i = 0; i < 4; i++) {
          result.m[row][column] += a.m[row][i] * b.m[i][column];
        }
      }
    }
    return result;
  }

  struct Camera {
    Vec3 eye;
    Vec3 forward = normalize(Vec3 { 0.0f, 0.0f, 0.0f } - eye);
    Vec3 right = normalize(cross({ 0.0f, 1.0f, 0.0f }, forward));
    Vec3 up = cross(forward, right);
    float scale = 1.0f / std::tan(0.5f);

    D3DMATRIX getView() const {
      return { { { right.x, up.x, forward.x, 0.0f, right.y, up.y, forward.y, 0.0f, right.z, up.z, forward.z, 0.0f,
                   -dot(right, eye), -dot(up, eye), -dot(forward, eye), 1.0f } } };
    }

    D3DMATRIX getProjection() const {
      constexpr float kNear = 0.1f;
      constexpr float kFar = 500.0f;
      constexpr float kDepth = kFar / (kFar - kNear);
      return { { { scale * kHeight / kWidth, 0.0f, 0.0f, 0.0f, 0.0f, scale, 0.0f, 0.0f, 0.0f, 0.0f, kDepth, 1.0f, 0.0f, 0.0f, -kNear * kDepth, 0.0f } } };
    }

    // Average linear brightness of the pixels around a point of the world.
    float getBrightness(const Picture& picture, const Vec3& point) const {
      const Vec3 offset = point - eye;
      const float depth = dot(offset, forward);
      const int32_t x = std::lround((dot(offset, right) * scale * kHeight / kWidth / depth * 0.5f + 0.5f) * kWidth);
      const int32_t y = std::lround((0.5f - dot(offset, up) * scale / depth * 0.5f) * kHeight);
      float sum = 0.0f;
      for (int32_t row = y - 6; row < y + 6; row++) {
        for (int32_t column = x - 6; column < x + 6; column++) {
          const uint32_t green = picture.pixels[row * kWidth + column] >> 8 & 0xff;
          sum += std::pow(green / 255.0f, 2.2f) / 144.0f;
        }
      }
      return sum;
    }
  };

  void addQuad(std::vector<Vertex>& vertices, std::vector<uint16_t>& indices, const Vec3& corner, const Vec3& edge1, const Vec3& edge2, const float tiles) {
    const uint16_t first = static_cast<uint16_t>(vertices.size());
    const Vec3 normal = normalize(cross(edge1, edge2));
    for (uint32_t i = 0; i < 4; i++) {
      const float s = static_cast<float>(i & 1);
      const float t = static_cast<float>(i >> 1);
      vertices.push_back({ { corner.x + edge1.x * s + edge2.x * t, corner.y + edge1.y * s + edge2.y * t, corner.z + edge1.z * s + edge2.z * t },
                           normal, s * tiles, t * tiles });
    }
    for (const uint16_t index : { 0, 1, 2, 2, 1, 3 }) {
      indices.push_back(first + index);
    }
  }

  Mesh createMesh(IDirect3DDevice9* device, const std::vector<Vertex>& vertices, const std::vector<uint16_t>& indices) {
    Mesh mesh;
    mesh.vertexCount = static_cast<uint32_t>(vertices.size());
    mesh.triangleCount = static_cast<uint32_t>(indices.size() / 3);
    const UINT vertexSize = static_cast<UINT>(vertices.size() * sizeof(Vertex));
    const UINT indexSize = static_cast<UINT>(indices.size() * sizeof(uint16_t));
    void* data = nullptr;
    device->CreateVertexBuffer(vertexSize, D3DUSAGE_WRITEONLY, D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1, D3DPOOL_MANAGED, &mesh.vertices, nullptr);
    mesh.vertices->Lock(0, 0, &data, 0);
    std::memcpy(data, vertices.data(), vertexSize);
    mesh.vertices->Unlock();
    device->CreateIndexBuffer(indexSize, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &mesh.indices, nullptr);
    mesh.indices->Lock(0, 0, &data, 0);
    std::memcpy(data, indices.data(), indexSize);
    mesh.indices->Unlock();
    return mesh;
  }

  IDirect3DTexture9* createCheckerTexture(IDirect3DDevice9* device) {
    constexpr uint32_t kSize = 64;
    IDirect3DTexture9* texture = nullptr;
    device->CreateTexture(kSize, kSize, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &texture, nullptr);
    D3DLOCKED_RECT locked;
    texture->LockRect(0, &locked, nullptr, 0);
    for (uint32_t y = 0; y < kSize; y++) {
      uint32_t* row = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(locked.pBits) + y * locked.Pitch);
      for (uint32_t x = 0; x < kSize; x++) {
        row[x] = ((x ^ y) & 32) != 0 ? 0xffb0a080 : 0xff807060;
      }
    }
    texture->UnlockRect(0);
    return texture;
  }

  bool readPicture(IDirect3DDevice9* device, IDirect3DSurface9* copy, Picture& picture) {
    IDirect3DSurface9* backBuffer = nullptr;
    if (FAILED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer))) {
      return false;
    }
    const HRESULT result = device->GetRenderTargetData(backBuffer, copy);
    backBuffer->Release();
    D3DLOCKED_RECT locked;
    if (FAILED(result) || FAILED(copy->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
      return false;
    }
    for (uint32_t y = 0; y < kHeight; y++) {
      std::memcpy(&picture.pixels[y * kWidth], static_cast<const uint8_t*>(locked.pBits) + y * locked.Pitch, kWidth * sizeof(uint32_t));
    }
    copy->UnlockRect();
    return true;
  }

  // The matrix comes in four constants, one for each output component. The box is placed by the matrix alone.
  constexpr char kVertexShader[] = R"(
    float4x4 toClip : register(c0);
    float3 toSun : register(c4);
    struct Output { float4 position : POSITION; float4 color : COLOR0; float2 uv : TEXCOORD0; };
    Output main(float3 position : POSITION, float3 normal : NORMAL, float2 uv : TEXCOORD0) {
      Output output;
      output.position = mul(float4(position, 1), toClip);
      output.color = float4(float3(0.25, 0.28, 0.31) + float3(0.8, 0.75, 0.7) * saturate(dot(normal, toSun)), 1);
      output.uv = uv;
      return output;
    })";

  IDirect3DVertexShader9* createVertexShader(IDirect3DDevice9* device) {
    const HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    const auto compile = compiler == nullptr ? nullptr
      : reinterpret_cast<decltype(&D3DCompile)>(reinterpret_cast<void*>(GetProcAddress(compiler, "D3DCompile")));
    if (compile == nullptr) {
      return nullptr;
    }
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    IDirect3DVertexShader9* shader = nullptr;
    if (SUCCEEDED(compile(kVertexShader, sizeof(kVertexShader) - 1, nullptr, nullptr, nullptr, "main", "vs_2_0", 0, 0, &code, &errors))) {
      device->CreateVertexShader(static_cast<const DWORD*>(code->GetBufferPointer()), &shader);
    } else if (errors != nullptr) {
      std::printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
    }
    return shader;
  }

  // The picture of the game on the left, the one with traced light on the right.
  void writePictures(const char* path, const Picture& left, const Picture& right) {
    BITMAPINFOHEADER info = {};
    info.biSize = sizeof(info);
    info.biWidth = kWidth * 2;
    info.biHeight = -static_cast<LONG>(kHeight);
    info.biPlanes = 1;
    info.biBitCount = 32;
    BITMAPFILEHEADER header = {};
    header.bfType = 0x4d42;
    header.bfOffBits = sizeof(header) + sizeof(info);
    header.bfSize = header.bfOffBits + kWidth * kHeight * 2 * sizeof(uint32_t);
    if (FILE* file = std::fopen(path, "wb")) {
      std::fwrite(&header, sizeof(header), 1, file);
      std::fwrite(&info, sizeof(info), 1, file);
      for (uint32_t y = 0; y < kHeight; y++) {
        std::fwrite(&left.pixels[y * kWidth], sizeof(uint32_t), kWidth, file);
        std::fwrite(&right.pixels[y * kWidth], sizeof(uint32_t), kWidth, file);
      }
      std::fclose(file);
    }
  }
}

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  if (argc < 3) {
    std::puts("usage: software_game_test.exe <d3d9.dll> <picture.bmp>");
    return 2;
  }
  const HMODULE library = LoadLibraryExA(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  using CreateFunction = IDirect3D9* (WINAPI*)(UINT);
  const CreateFunction create = library == nullptr ? nullptr
    : reinterpret_cast<CreateFunction>(reinterpret_cast<void*>(GetProcAddress(library, "Direct3DCreate9")));
  if (create == nullptr) {
    std::printf("cannot load %s: %lu\n", argv[1], GetLastError());
    return 2;
  }

  WNDCLASSA windowClass = {};
  windowClass.lpfnWndProc = DefWindowProcA;
  windowClass.hInstance = GetModuleHandleA(nullptr);
  windowClass.lpszClassName = "SoftwareGameTest";
  RegisterClassA(&windowClass);
  const HWND window = CreateWindowA(windowClass.lpszClassName, "game", WS_POPUP | WS_VISIBLE, 0, 0, kWidth, kHeight,
                                    nullptr, nullptr, windowClass.hInstance, nullptr);

  IDirect3D9* d3d = create(D3D_SDK_VERSION);
  D3DPRESENT_PARAMETERS parameters = {};
  parameters.BackBufferWidth = kWidth;
  parameters.BackBufferHeight = kHeight;
  parameters.BackBufferFormat = D3DFMT_X8R8G8B8;
  parameters.BackBufferCount = 1;
  // Keeps the back buffer after it was presented, which is when it holds the traced light.
  parameters.SwapEffect = D3DSWAPEFFECT_COPY;
  parameters.hDeviceWindow = window;
  parameters.Windowed = TRUE;
  parameters.EnableAutoDepthStencil = TRUE;
  parameters.AutoDepthStencilFormat = D3DFMT_D24S8;
  parameters.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
  IDirect3DDevice9* device = nullptr;
  const HRESULT created = d3d == nullptr ? E_FAIL
    : d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window, D3DCREATE_HARDWARE_VERTEXPROCESSING, &parameters, &device);
  if (FAILED(created)) {
    std::printf("cannot create the device: 0x%lx\n", static_cast<unsigned long>(created));
    return 2;
  }

  std::vector<Vertex> vertices;
  std::vector<uint16_t> indices;
  addQuad(vertices, indices, { -30.0f, 0.0f, -30.0f }, { 0.0f, 0.0f, 60.0f }, { 60.0f, 0.0f, 0.0f }, 60.0f);
  const Mesh floor = createMesh(device, vertices, indices);
  vertices.clear();
  indices.clear();
  addQuad(vertices, indices, { -1.0f, 4.0f, -1.0f }, { 0.0f, 0.0f, 2.0f }, { 2.0f, 0.0f, 0.0f }, 2.0f);
  addQuad(vertices, indices, { -1.0f, 0.0f, -1.0f }, { 0.0f, 4.0f, 0.0f }, { 2.0f, 0.0f, 0.0f }, 2.0f);
  addQuad(vertices, indices, { 1.0f, 0.0f, 1.0f }, { 0.0f, 4.0f, 0.0f }, { -2.0f, 0.0f, 0.0f }, 2.0f);
  addQuad(vertices, indices, { -1.0f, 0.0f, 1.0f }, { 0.0f, 4.0f, 0.0f }, { 0.0f, 0.0f, -2.0f }, 2.0f);
  addQuad(vertices, indices, { 1.0f, 0.0f, -1.0f }, { 0.0f, 4.0f, 0.0f }, { 0.0f, 0.0f, 2.0f }, 2.0f);
  const Mesh box = createMesh(device, vertices, indices);
  IDirect3DTexture9* texture = createCheckerTexture(device);
  IDirect3DSurface9* copy = nullptr;
  device->CreateOffscreenPlainSurface(kWidth, kHeight, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &copy, nullptr);

  const bool usesShader = argc > 3 && std::strcmp(argv[3], "shader") == 0;
  IDirect3DVertexShader9* shader = usesShader ? createVertexShader(device) : nullptr;
  if (usesShader && shader == nullptr) {
    std::puts("cannot create the vertex shader");
    return 2;
  }

  Camera camera = {};
  Picture game;
  Picture traced;
  const DWORD start = GetTickCount();
  uint32_t frame = 0;
  bool isRead = true;
  for (; frame < kFrameCount && GetTickCount() - start < kTimeLimitMs; frame++) {
    MSG message;
    while (PeekMessageA(&message, nullptr, 0, 0, PM_REMOVE)) {
      DispatchMessageA(&message);
    }
    device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff90b0e0, 1.0f, 0);
    device->BeginScene();
    // The camera moves, because geometry out of vertex shaders is only trusted when it stays in place meanwhile.
    camera = Camera { { 0.02f * frame - 0.9f, 8.0f, -14.0f } };
    const D3DMATRIX world = { { { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f } } };
    const D3DMATRIX view = camera.getView();
    const D3DMATRIX projection = camera.getProjection();
    device->SetTransform(D3DTS_WORLD, &world);
    device->SetTransform(D3DTS_VIEW, &view);
    device->SetTransform(D3DTS_PROJECTION, &projection);

    D3DLIGHT9 sun = {};
    sun.Type = D3DLIGHT_DIRECTIONAL;
    sun.Diffuse = { 0.8f, 0.75f, 0.7f, 1.0f };
    sun.Direction = { kSunlightDirection.x, kSunlightDirection.y, kSunlightDirection.z };
    device->SetLight(0, &sun);
    device->LightEnable(0, TRUE);
    D3DMATERIAL9 material = {};
    material.Diffuse = { 1.0f, 1.0f, 1.0f, 1.0f };
    material.Ambient = material.Diffuse;
    device->SetMaterial(&material);
    device->SetRenderState(D3DRS_LIGHTING, TRUE);
    device->SetRenderState(D3DRS_AMBIENT, 0xff404850);
    device->SetRenderState(D3DRS_ZENABLE, TRUE);
    device->SetRenderState(D3DRS_CULLMODE, D3DCULL_CCW);
    device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    device->SetTexture(0, texture);
    device->SetFVF(D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_TEX1);
    if (usesShader) {
      const D3DMATRIX toClip = multiply(view, projection);
      D3DMATRIX columns;
      for (uint32_t i = 0; i < 16; i++) {
        columns.m[i / 4][i % 4] = toClip.m[i % 4][i / 4];
      }
      const Vec3 toSun = normalize({ -kSunlightDirection.x, -kSunlightDirection.y, -kSunlightDirection.z });
      const float sunConstant[4] = { toSun.x, toSun.y, toSun.z, 0.0f };
      device->SetVertexShader(shader);
      device->SetVertexShaderConstantF(0, &columns.m[0][0], 4);
      device->SetVertexShaderConstantF(4, sunConstant, 1);
    }
    for (const Mesh* mesh : { &floor, &box }) {
      device->SetStreamSource(0, mesh->vertices, 0, sizeof(Vertex));
      device->SetIndices(mesh->indices);
      device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, mesh->vertexCount, 0, mesh->triangleCount);
    }
    device->EndScene();

    const bool isLast = frame + 1 == kFrameCount;
    if (isLast) {
      isRead = readPicture(device, copy, game);
    }
    const HRESULT presented = device->Present(nullptr, nullptr, nullptr, nullptr);
    if (FAILED(presented)) {
      std::printf("present failed in frame %u: 0x%lx\n", frame, static_cast<unsigned long>(presented));
      return 1;
    }
    if (isLast) {
      isRead = isRead && readPicture(device, copy, traced);
    }
  }
  std::printf("%u frames in %.1f s\n", frame, (GetTickCount() - start) / 1000.0);
  if (frame < kFrameCount || !isRead) {
    std::puts("WRONG: the game did not get to its last picture");
    return 1;
  }
  writePictures(argv[2], game, traced);

  int failures = 0;
  const auto check = [&](const bool isRight, const char* what) {
    std::printf("%s: %s\n", isRight ? "right" : "WRONG", what);
    failures += isRight ? 0 : 1;
  };
  // The camera looks down onto the floor, so the bottom of the picture must differ from the sky in the corner.
  check(((game.pixels[(kHeight - 10) * kWidth + kWidth / 2] ^ game.pixels[0]) & 0xf0f0f0) != 0, "the game draws its floor");
  // Seven tiles of the texture apart, so both show the same part of it.
  constexpr Vec3 kInShadow = { 2.2f, 0.0f, 1.0f };
  constexpr Vec3 kInSun = { -4.8f, 0.0f, 1.0f };
  const float gameRatio = camera.getBrightness(game, kInShadow) / camera.getBrightness(game, kInSun);
  const float tracedRatio = camera.getBrightness(traced, kInShadow) / camera.getBrightness(traced, kInSun);
  std::printf("floor beside the box compared with open floor: %.3f in the game, %.3f with traced light\n", gameRatio, tracedRatio);
  std::printf("open floor: %.3f in the game, %.3f with traced light\n",
              camera.getBrightness(game, kInSun), camera.getBrightness(traced, kInSun));
  check(gameRatio > 0.85f && gameRatio < 1.15f, "the game draws no shadow");
  check(tracedRatio < 0.8f * gameRatio, "the traced light adds the shadow of the box");
  const float change = camera.getBrightness(traced, kInSun) / camera.getBrightness(game, kInSun);
  check(change > 0.6f && change < 1.7f, "the open floor keeps about its brightness");
  uint32_t skyChanges = 0;
  for (uint32_t x = 0; x < kWidth; x++) {
    skyChanges += ((game.pixels[x] ^ traced.pixels[x]) & 0xfcfcfc) != 0 ? 1 : 0;
  }
  check(skyChanges == 0, "the sky stays as the game drew it");
  std::printf("%d checks failed\n", failures);
  return failures == 0 ? 0 : 1;
}
