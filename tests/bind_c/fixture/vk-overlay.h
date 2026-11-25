/* H9.3a: Vulkan-shaped declarations for the vk-trimmed.xml overlay. */
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef struct VkCommandBuffer_T* VkCommandBuffer;
typedef uint64_t VkBuffer;
typedef uint64_t VkDeviceSize;
typedef struct VkLayerProperties {
    char layerName[256];
} VkLayerProperties;
typedef int VkResult;
VkResult vkEnumerateInstanceLayerProperties(uint32_t* pPropertyCount,
                                            VkLayerProperties* pProperties);
void vkCmdBindVertexBuffers(VkCommandBuffer commandBuffer, uint32_t firstBinding,
                            uint32_t bindingCount, const VkBuffer* pBuffers,
                            const VkDeviceSize* pOffsets);
void vkCmdSetSampleMaskEXT(VkCommandBuffer commandBuffer, uint32_t samples,
                           const uint32_t* pSampleMask);
void vkSetLabel(const char* pName);
