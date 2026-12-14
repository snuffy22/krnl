// Vulkan 1.0 freestanding client API header
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

// Lightweight Vulkan 1.0 C/C++ frontend built on gpu/core/ + GfxIr + /dev/dri/card0.
// Compiles VkGraphicsPipelineCreateInfo directly into gpu::core::PipelineDesc and
// decodes SPIR-V shader modules via gpu::core::ir::parse_spirv() -> optimize() -> emit_tgsi().

using VkFlags        = uint32_t;
using VkBool32       = uint32_t;
using VkDeviceSize   = uint64_t;
using VkSampleMask   = uint32_t;

constexpr VkBool32 VK_FALSE = 0u;
constexpr VkBool32 VK_TRUE  = 1u;

#define VK_NULL_HANDLE nullptr

struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;
struct VkSwapchainKHR_T;
struct VkRenderPass_T;
struct VkShaderModule_T;
struct VkPipelineLayout_T;
struct VkPipeline_T;
struct VkBuffer_T;
struct VkDeviceMemory_T;
struct VkImage_T;
struct VkCommandPool_T;
struct VkCommandBuffer_T;
struct VkDescriptorSetLayout_T;
struct VkDescriptorPool_T;
struct VkDescriptorSet_T;
struct VkFence_T;
struct VkSampler_T;
struct VkImageView_T;
struct VkFramebuffer_T;

using VkInstance            = VkInstance_T*;
using VkPhysicalDevice      = VkPhysicalDevice_T*;
using VkDevice              = VkDevice_T*;
using VkQueue               = VkQueue_T*;
using VkSwapchainKHR        = VkSwapchainKHR_T*;
using VkRenderPass          = VkRenderPass_T*;
using VkShaderModule        = VkShaderModule_T*;
using VkPipelineLayout      = VkPipelineLayout_T*;
using VkPipeline            = VkPipeline_T*;
using VkBuffer              = VkBuffer_T*;
using VkDeviceMemory        = VkDeviceMemory_T*;
using VkImage               = VkImage_T*;
using VkCommandPool         = VkCommandPool_T*;
using VkCommandBuffer       = VkCommandBuffer_T*;
using VkDescriptorSetLayout = VkDescriptorSetLayout_T*;
using VkDescriptorPool      = VkDescriptorPool_T*;
using VkDescriptorSet       = VkDescriptorSet_T*;
using VkFence               = VkFence_T*;
using VkSampler             = VkSampler_T*;
using VkImageView           = VkImageView_T*;
using VkFramebuffer         = VkFramebuffer_T*;

enum VkResult : int32_t {
    VK_SUCCESS                      = 0,
    VK_ERROR_OUT_OF_HOST_MEMORY     = -1,
    VK_ERROR_OUT_OF_DEVICE_MEMORY   = -2,
    VK_ERROR_INITIALIZATION_FAILED  = -3,
    VK_ERROR_DEVICE_LOST            = -4,
    VK_ERROR_FEATURE_NOT_PRESENT    = -8,
    VK_ERROR_FORMAT_NOT_SUPPORTED   = -11,
    VK_ERROR_INVALID_SHADER_NV      = -1000012000,
};

enum VkStructureType : uint32_t {
    VK_STRUCTURE_TYPE_APPLICATION_INFO                         = 0,
    VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO                     = 1,
    VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO                 = 2,
    VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO                       = 3,
    VK_STRUCTURE_TYPE_SUBMIT_INFO                              = 4,
    VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO                     = 5,
    VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO                       = 12,
    VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO                        = 14,
    VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO                = 16,
    VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO        = 18,
    VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO  = 19,
    VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO= 20,
    VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO      = 22,
    VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO = 23,
    VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO = 25,
    VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO   = 26,
    VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO            = 28,
    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO              = 30,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO        = 32,
    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO              = 33,
    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO             = 34,
    VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET                     = 35,
    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO                  = 38,
    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO                 = 39,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO             = 40,
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO                = 42,
    VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO                   = 43,
    VK_STRUCTURE_TYPE_FENCE_CREATE_INFO                        = 8,
    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO                   = 15,
    VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO                      = 31,
    VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO                  = 37,
    VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR                = 1000001000,
    VK_STRUCTURE_TYPE_PRESENT_INFO_KHR                         = 1000001001,
};

enum VkBlendFactor : uint32_t {
    VK_BLEND_FACTOR_ZERO                = 0,
    VK_BLEND_FACTOR_ONE                 = 1,
    VK_BLEND_FACTOR_SRC_COLOR           = 2,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR = 3,
    VK_BLEND_FACTOR_DST_COLOR           = 4,
    VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR = 5,
    VK_BLEND_FACTOR_SRC_ALPHA           = 6,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA = 7,
    VK_BLEND_FACTOR_DST_ALPHA           = 8,
    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA = 9,
};

enum VkFilter : uint32_t {
    VK_FILTER_NEAREST = 0,
    VK_FILTER_LINEAR  = 1,
};

enum VkSamplerAddressMode : uint32_t {
    VK_SAMPLER_ADDRESS_MODE_REPEAT          = 0,
    VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT = 1,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE   = 2,
};

enum VkBlendOp : uint32_t {
    VK_BLEND_OP_ADD = 0,
};

enum VkIndexType : uint32_t {
    VK_INDEX_TYPE_UINT16 = 0,
    VK_INDEX_TYPE_UINT32 = 1,
};

enum VkDescriptorType : uint32_t {
    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER = 1,
};

enum VkFormat : uint32_t {
    VK_FORMAT_UNDEFINED          = 0,
    VK_FORMAT_B8G8R8A8_UNORM     = 44,
    VK_FORMAT_R32G32_SFLOAT      = 103,
    VK_FORMAT_R32G32B32_SFLOAT   = 106,
    VK_FORMAT_R32G32B32A32_SFLOAT= 109,
    VK_FORMAT_D16_UNORM          = 124,
};

enum VkPrimitiveTopology : uint32_t {
    VK_PRIMITIVE_TOPOLOGY_POINT_LIST     = 0,
    VK_PRIMITIVE_TOPOLOGY_LINE_LIST      = 1,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST  = 3,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP = 4,
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN   = 5,
};

enum VkCullModeFlagBits : uint32_t {
    VK_CULL_MODE_NONE      = 0,
    VK_CULL_MODE_FRONT_BIT = 1,
    VK_CULL_MODE_BACK_BIT  = 2,
};

enum VkFrontFace : uint32_t {
    VK_FRONT_FACE_COUNTER_CLOCKWISE = 0,
    VK_FRONT_FACE_CLOCKWISE         = 1,
};

enum VkCompareOp : uint32_t {
    VK_COMPARE_OP_NEVER            = 0,
    VK_COMPARE_OP_LESS             = 1,
    VK_COMPARE_OP_EQUAL            = 2,
    VK_COMPARE_OP_LESS_OR_EQUAL    = 3,
    VK_COMPARE_OP_GREATER          = 4,
    VK_COMPARE_OP_NOT_EQUAL        = 5,
    VK_COMPARE_OP_GREATER_OR_EQUAL = 6,
    VK_COMPARE_OP_ALWAYS           = 7,
};

enum VkShaderStageFlagBits : uint32_t {
    VK_SHADER_STAGE_VERTEX_BIT   = 0x00000001u,
    VK_SHADER_STAGE_FRAGMENT_BIT = 0x00000010u,
};

enum VkPipelineBindPoint : uint32_t {
    VK_PIPELINE_BIND_POINT_GRAPHICS = 0,
};

enum VkBufferUsageFlagBits : uint32_t {
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT  = 0x00000001u,
    VK_BUFFER_USAGE_INDEX_BUFFER_BIT  = 0x00000040u,
    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT = 0x00000080u,
};

enum VkImageUsageFlagBits : uint32_t {
    VK_IMAGE_USAGE_TRANSFER_DST_BIT = 0x00000002u,
    VK_IMAGE_USAGE_SAMPLED_BIT      = 0x00000004u,
};

enum VkSubpassContents : uint32_t {
    VK_SUBPASS_CONTENTS_INLINE = 0,
};

struct VkExtent2D { uint32_t width, height; };
struct VkOffset2D { int32_t x, y; };
struct VkRect2D   { VkOffset2D offset; VkExtent2D extent; };

struct VkViewport {
    float x, y, width, height, minDepth, maxDepth;
};

struct VkClearColorValue {
    float float32[4];
};

struct VkClearDepthStencilValue {
    float    depth;
    uint32_t stencil;
};

union VkClearValue {
    VkClearColorValue        color;
    VkClearDepthStencilValue depthStencil;
};

struct VkApplicationInfo {
    VkStructureType sType;
    const void*     pNext;
    const char*     pApplicationName;
    uint32_t        applicationVersion;
    const char*     pEngineName;
    uint32_t        engineVersion;
    uint32_t        apiVersion;
};

struct VkInstanceCreateInfo {
    VkStructureType          sType;
    const void*              pNext;
    VkFlags                  flags;
    const VkApplicationInfo* pApplicationInfo;
};

struct VkPhysicalDeviceProperties {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t maxImageDimension2D;
    uint32_t screenWidth;
    uint32_t screenHeight;
    VkBool32 hw3dSupported;
    VkBool32 depthBufferSupported;
    char     deviceName[64];
};

struct VkDeviceCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFlags         flags;
};

struct VkSwapchainCreateInfoKHR {
    VkStructureType sType;
    const void*     pNext;
    VkExtent2D      imageExtent;
    VkFormat        imageFormat;
    VkBool32        vsync;
};

struct VkPresentInfoKHR {
    VkStructureType       sType;
    const void*           pNext;
    uint32_t              swapchainCount;
    const VkSwapchainKHR* pSwapchains;
    const uint32_t*       pImageIndices;
};

struct VkBufferCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkDeviceSize    size;
    VkFlags         usage;
};

struct VkMemoryAllocateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkDeviceSize    allocationSize;
    uint32_t        memoryTypeIndex;
};

struct VkImageCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFormat        format;
    VkExtent2D      extent;
    VkFlags         usage;
};

struct VkBufferImageCopy {
    VkDeviceSize bufferOffset;
    VkExtent2D   imageExtent;
};

struct VkShaderModuleCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    size_t          codeSize;
    const uint32_t* pCode;
};

struct VkPipelineShaderStageCreateInfo {
    VkStructureType       sType;
    const void*           pNext;
    VkShaderStageFlagBits stage;
    VkShaderModule        module;
    const char*           pName;
};

struct VkVertexInputBindingDescription {
    uint32_t binding;
    uint32_t stride;
};

struct VkVertexInputAttributeDescription {
    uint32_t location;
    uint32_t binding;
    VkFormat format;
    uint32_t offset;
};

struct VkPipelineVertexInputStateCreateInfo {
    VkStructureType                          sType;
    const void*                              pNext;
    uint32_t                                 vertexBindingDescriptionCount;
    const VkVertexInputBindingDescription*   pVertexBindingDescriptions;
    uint32_t                                 vertexAttributeDescriptionCount;
    const VkVertexInputAttributeDescription* pVertexAttributeDescriptions;
};

struct VkPipelineInputAssemblyStateCreateInfo {
    VkStructureType     sType;
    const void*         pNext;
    VkPrimitiveTopology topology;
};

struct VkPipelineRasterizationStateCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFlags         cullMode;
    VkFrontFace     frontFace;
};

struct VkPipelineDepthStencilStateCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkBool32        depthTestEnable;
    VkBool32        depthWriteEnable;
    VkCompareOp     depthCompareOp;
};

struct VkPipelineColorBlendAttachmentState {
    VkBool32      blendEnable;
    VkBlendFactor srcColorBlendFactor;
    VkBlendFactor dstColorBlendFactor;
    VkBlendOp     colorBlendOp;
    VkFlags       colorWriteMask = 0xFu;
};

struct VkPipelineColorBlendStateCreateInfo {
    VkStructureType                            sType;
    const void*                                pNext;
    uint32_t                                   attachmentCount;
    const VkPipelineColorBlendAttachmentState* pAttachments;
};

struct VkDescriptorSetLayoutCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    uint32_t        bindingCount;
};

struct VkDescriptorPoolCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    uint32_t        maxSets;
};

struct VkDescriptorSetAllocateInfo {
    VkStructureType              sType;
    const void*                  pNext;
    VkDescriptorPool             descriptorPool;
    uint32_t                     descriptorSetCount;
    const VkDescriptorSetLayout* pSetLayouts;
};

struct VkDescriptorImageInfo {
    VkImage   image;
    VkSampler sampler = VK_NULL_HANDLE;
};

struct VkSamplerCreateInfo {
    VkStructureType      sType;
    const void*          pNext;
    VkFilter             magFilter;
    VkFilter             minFilter;
    VkSamplerAddressMode addressModeU;
    VkSamplerAddressMode addressModeV;
};

struct VkImageViewCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkImage         image;
    VkFormat        format;
};

struct VkFramebufferCreateInfo {
    VkStructureType    sType;
    const void*        pNext;
    VkRenderPass       renderPass;
    uint32_t           attachmentCount;
    const VkImageView* pAttachments;
    uint32_t           width;
    uint32_t           height;
};

struct VkWriteDescriptorSet {
    VkStructureType              sType;
    const void*                  pNext;
    VkDescriptorSet              dstSet;
    uint32_t                     dstBinding;
    VkDescriptorType             descriptorType;
    const VkDescriptorImageInfo* pImageInfo;
};

struct VkFenceCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFlags         flags;
};

struct VkPipelineLayoutCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    uint32_t        pushConstantRangeCount;
};

struct VkGraphicsPipelineCreateInfo {
    VkStructureType                               sType;
    const void*                                   pNext;
    uint32_t                                      stageCount;
    const VkPipelineShaderStageCreateInfo*        pStages;
    const VkPipelineVertexInputStateCreateInfo*   pVertexInputState;
    const VkPipelineInputAssemblyStateCreateInfo* pInputAssemblyState;
    const VkPipelineRasterizationStateCreateInfo* pRasterizationState;
    const VkPipelineDepthStencilStateCreateInfo*  pDepthStencilState;
    VkPipelineLayout                              layout;
    VkRenderPass                                  renderPass;
    const VkPipelineColorBlendStateCreateInfo*    pColorBlendState = nullptr;
};

struct VkRenderPassCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFormat        colorFormat;
    VkBool32        hasDepth;
};

struct VkRenderPassBeginInfo {
    VkStructureType     sType;
    const void*         pNext;
    VkRenderPass        renderPass;
    VkRect2D            renderArea;
    uint32_t            clearValueCount;
    const VkClearValue* pClearValues;
    VkFramebuffer       framebuffer = VK_NULL_HANDLE;
};

struct VkCommandPoolCreateInfo {
    VkStructureType sType;
    const void*     pNext;
    uint32_t        queueFamilyIndex;
};

struct VkCommandBufferAllocateInfo {
    VkStructureType sType;
    const void*     pNext;
    VkCommandPool   commandPool;
    uint32_t        commandBufferCount;
};

struct VkCommandBufferBeginInfo {
    VkStructureType sType;
    const void*     pNext;
    VkFlags         flags;
};

struct VkSubmitInfo {
    VkStructureType        sType;
    const void*            pNext;
    uint32_t               commandBufferCount;
    const VkCommandBuffer* pCommandBuffers;
};

// Instance / PhysicalDevice / Device
VkResult vkCreateInstance(const VkInstanceCreateInfo* pCreateInfo, VkInstance* pInstance);
void     vkDestroyInstance(VkInstance instance);
VkResult vkEnumeratePhysicalDevices(VkInstance instance, uint32_t* pCount, VkPhysicalDevice* pDevices);
void     vkGetPhysicalDeviceProperties(VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties* pProperties);
VkResult vkCreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo* pCreateInfo, VkDevice* pDevice);
void     vkDestroyDevice(VkDevice device);
void     vkGetDeviceQueue(VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue* pQueue);
VkResult vkDeviceWaitIdle(VkDevice device);

// Swapchain
VkResult vkCreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* pCreateInfo, VkSwapchainKHR* pSwapchain);
void     vkDestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain);
VkResult vkAcquireNextImageKHR(VkDevice device, VkSwapchainKHR swapchain, uint32_t* pImageIndex);
VkResult vkQueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* pPresentInfo);

// Buffers, Memory & Images
VkResult vkCreateBuffer(VkDevice device, const VkBufferCreateInfo* pCreateInfo, VkBuffer* pBuffer);
void     vkDestroyBuffer(VkDevice device, VkBuffer buffer);
VkResult vkAllocateMemory(VkDevice device, const VkMemoryAllocateInfo* pAllocateInfo, VkDeviceMemory* pMemory);
void     vkFreeMemory(VkDevice device, VkDeviceMemory memory);
VkResult vkBindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset);
VkResult vkMapMemory(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void** ppData);
void     vkUnmapMemory(VkDevice device, VkDeviceMemory memory);
VkResult vkCreateImage(VkDevice device, const VkImageCreateInfo* pCreateInfo, VkImage* pImage);
void     vkDestroyImage(VkDevice device, VkImage image);
VkResult vkCreateImageView(VkDevice device, const VkImageViewCreateInfo* pCreateInfo, VkImageView* pView);
void     vkDestroyImageView(VkDevice device, VkImageView view);
VkResult vkCreateSampler(VkDevice device, const VkSamplerCreateInfo* pCreateInfo, VkSampler* pSampler);
void     vkDestroySampler(VkDevice device, VkSampler sampler);
VkResult vkCreateFramebuffer(VkDevice device, const VkFramebufferCreateInfo* pCreateInfo, VkFramebuffer* pFramebuffer);
void     vkDestroyFramebuffer(VkDevice device, VkFramebuffer framebuffer);

// Shaders, RenderPass & Pipelines
VkResult vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo* pCreateInfo, VkShaderModule* pShaderModule);
void     vkDestroyShaderModule(VkDevice device, VkShaderModule shaderModule);
size_t   vkGetShaderModuleTgsi(VkShaderModule shaderModule, char* out, size_t outCap);
VkResult vkCreateRenderPass(VkDevice device, const VkRenderPassCreateInfo* pCreateInfo, VkRenderPass* pRenderPass);
void     vkDestroyRenderPass(VkDevice device, VkRenderPass renderPass);
VkResult vkCreatePipelineLayout(VkDevice device, const VkPipelineLayoutCreateInfo* pCreateInfo, VkPipelineLayout* pLayout);
void     vkDestroyPipelineLayout(VkDevice device, VkPipelineLayout layout);
VkResult vkCreateGraphicsPipelines(VkDevice device, uint32_t createInfoCount,
                                   const VkGraphicsPipelineCreateInfo* pCreateInfos, VkPipeline* pPipelines);
void     vkDestroyPipeline(VkDevice device, VkPipeline pipeline);

// Descriptor Sets & Fences
VkResult vkCreateDescriptorSetLayout(VkDevice device, const VkDescriptorSetLayoutCreateInfo* pCreateInfo, VkDescriptorSetLayout* pLayout);
void     vkDestroyDescriptorSetLayout(VkDevice device, VkDescriptorSetLayout layout);
VkResult vkCreateDescriptorPool(VkDevice device, const VkDescriptorPoolCreateInfo* pCreateInfo, VkDescriptorPool* pPool);
void     vkDestroyDescriptorPool(VkDevice device, VkDescriptorPool pool);
VkResult vkAllocateDescriptorSets(VkDevice device, const VkDescriptorSetAllocateInfo* pAllocateInfo, VkDescriptorSet* pSets);
void     vkUpdateDescriptorSets(VkDevice device, uint32_t writeCount, const VkWriteDescriptorSet* pWrites);
VkResult vkCreateFence(VkDevice device, const VkFenceCreateInfo* pCreateInfo, VkFence* pFence);
void     vkDestroyFence(VkDevice device, VkFence fence);
VkResult vkWaitForFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences, VkBool32 waitAll, uint64_t timeout);
VkResult vkResetFences(VkDevice device, uint32_t fenceCount, const VkFence* pFences);

// Command Buffers & Queue Submission
VkResult vkCreateCommandPool(VkDevice device, const VkCommandPoolCreateInfo* pCreateInfo, VkCommandPool* pPool);
void     vkDestroyCommandPool(VkDevice device, VkCommandPool pool);
VkResult vkAllocateCommandBuffers(VkDevice device, const VkCommandBufferAllocateInfo* pAllocateInfo, VkCommandBuffer* pCmdBufs);
VkResult vkBeginCommandBuffer(VkCommandBuffer cmdBuf, const VkCommandBufferBeginInfo* pBeginInfo);
VkResult vkEndCommandBuffer(VkCommandBuffer cmdBuf);
void     vkCmdBeginRenderPass(VkCommandBuffer cmdBuf, const VkRenderPassBeginInfo* pBeginInfo, VkSubpassContents contents);
void     vkCmdEndRenderPass(VkCommandBuffer cmdBuf);
void     vkCmdBindPipeline(VkCommandBuffer cmdBuf, VkPipelineBindPoint bindPoint, VkPipeline pipeline);
void     vkCmdBindDescriptorSets(VkCommandBuffer cmdBuf, VkPipelineBindPoint bindPoint, VkPipelineLayout layout,
                                 uint32_t firstSet, uint32_t setCount, const VkDescriptorSet* pSets);
void     vkCmdSetViewport(VkCommandBuffer cmdBuf, uint32_t firstViewport, uint32_t viewportCount, const VkViewport* pViewports);
void     vkCmdSetScissor(VkCommandBuffer cmdBuf, uint32_t firstScissor, uint32_t scissorCount, const VkRect2D* pScissors);
void     vkCmdPushConstants(VkCommandBuffer cmdBuf, VkPipelineLayout layout, VkFlags stageFlags,
                            uint32_t offset, uint32_t size, const void* pValues);
void     vkCmdBindVertexBuffers(VkCommandBuffer cmdBuf, uint32_t firstBinding, uint32_t bindingCount,
                                const VkBuffer* pBuffers, const VkDeviceSize* pOffsets);
void     vkCmdBindIndexBuffer(VkCommandBuffer cmdBuf, VkBuffer buffer, VkDeviceSize offset, VkIndexType indexType);
void     vkCmdCopyBufferToImage(VkCommandBuffer cmdBuf, VkBuffer srcBuffer, VkImage dstImage,
                                uint32_t regionCount, const VkBufferImageCopy* pRegions);
void     vkCmdDraw(VkCommandBuffer cmdBuf, uint32_t vertexCount, uint32_t instanceCount,
                   uint32_t firstVertex, uint32_t firstInstance);
void     vkCmdDrawIndexed(VkCommandBuffer cmdBuf, uint32_t indexCount, uint32_t instanceCount,
                          uint32_t firstIndex, int32_t vertexOffset, uint32_t firstInstance);
VkResult vkQueueSubmit(VkQueue queue, uint32_t submitCount, const VkSubmitInfo* pSubmits, VkFence fence = VK_NULL_HANDLE);
