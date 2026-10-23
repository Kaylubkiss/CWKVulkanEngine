#include "GLTFModel.h"
#include "Model.h"
#include <glm/gtc/type_ptr.hpp>
#include <fastgltf/core.hpp>
#include <fastgltf/types.hpp>
#include <fastgltf/tools.hpp>
#include <variant>

GLTFModel::GLTFModel( const vk::Device* device, const std::filesystem::path& filePath )
{
	fastgltf::Options gltfOptions =
		fastgltf::Options::DontRequireValidAssetMember |
		fastgltf::Options::AllowDouble |
		fastgltf::Options::GenerateMeshIndices |
		fastgltf::Options::LoadExternalBuffers |
		fastgltf::Options::DecomposeNodeMatrices;

	fastgltf::GltfFileStream data(filePath);

	fastgltf::Expected<fastgltf::Asset> expected_asset(fastgltf::Error::None);
	fastgltf::Asset asset;
	fastgltf::Parser parser;

	expected_asset = parser.loadGltf(data, filePath.parent_path(), gltfOptions);

	if (expected_asset.error() != fastgltf::Error::None) {
		std::cerr << "Couldn't load in specified data\n";
		throw std::runtime_error("LoadObject() failed");
	}

	asset = std::move(expected_asset.get());

	if (fastgltf::validate(asset) != fastgltf::Error::None)
	{
		std::cerr << "object is an invalid gltf file!\n";
		throw std::runtime_error("LoadObject() failed");
	}

	std::cout << "successfully loaded " << filePath.string() << std::endl;

	std::vector<Vertex> vertices;
	//much safer to assume that values will lie in a larger range, can always
	//downcast otherwise.
	std::vector<uint32_t> indices_32;

	auto& scene = asset.scenes[0];
	for (auto nodeIndex : scene.nodeIndices)
	{
		AddSceneNodeIndex(nodeIndex);
	}

	for (auto& node : asset.nodes)
	{
		Node newNode = {};

		newNode.name = node.name;
		newNode.meshIndex = node.meshIndex;
		newNode.skinIndex = node.skinIndex;

		for (auto& child : node.children)
		{
			newNode.childrenIndices.push_back(child);
		}

		//fastgltf automatically decomposes 4x4 matrices
		fastgltf::TRS trs = std::get<fastgltf::TRS>(node.transform);

		fastgltf::math::fmat4x4 transform = fastgltf::math::fmat4x4(1.0);
		transform = fastgltf::math::translate(transform, trs.translation);
		transform = fastgltf::math::rotate(transform, trs.rotation);
		transform = fastgltf::math::scale(transform, trs.scale);

		newNode.rotation = glm::quat(trs.rotation[3], trs.rotation[0], trs.rotation[1], trs.rotation[2]);
		newNode.scale = glm::make_vec3(trs.scale.data());
		newNode.translation = glm::make_vec3(trs.translation.data());

		AddNode(newNode);
	}

	//update parent pointer for children
	for (auto& node : m_nodes)
	{
		for (size_t childIndex : node.childrenIndices)
		{
			m_nodes[childIndex].parent = &node;
		}
	}

	for (auto& image : asset.images)
	{
		std::string texture_name = LoadImage(image);
		if (texture_name.empty() == false)
		{
			AddTextureName(texture_name);
		}
	}

	LoadMeshes(asset, vertices, indices_32);
	LoadAnimations(asset);
	LoadSkins( device, asset );

	size_t vertexBufferSize = vertices.size() * sizeof(vertices[0]);
	size_t indexBufferSize;
	void* indicesData = indices_32.data();

	std::vector<uint16_t> indices_16;
	if (m_indexBufferType == VK_INDEX_TYPE_UINT16)
	{
		indices_16.resize(indices_32.size());
		for (size_t i = 0; i < indices_16.size(); ++i)
		{
			indices_16[i] = static_cast<uint16_t>(indices_32[i]);
		}

		indexBufferSize = indices_16.size() * sizeof(indices_16[0]);
		indicesData = indices_16.data();

		CalculateTangentBitangent(vertices, indices_16);
	}
	else
	{
		indexBufferSize = indices_32.size() * sizeof(indices_32[0]);

		CalculateTangentBitangent(vertices, indices_32);
	}

	auto& vertexBuffer = GetVertexBuffer();
	auto& indexBuffer = GetIndexBuffer();

	vertexBuffer = device->CreateBuffer(
		vertexBufferSize,
		VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
		vertices.data());

	indexBuffer = device->CreateBuffer(
		indexBufferSize,
		VK_BUFFER_USAGE_INDEX_BUFFER_BIT ,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
		indicesData);
}

void GLTFModel::Draw( const vk::DrawInfo& drawInfo )
{
	constexpr VkDeviceSize offsets[1] = { 0 };

	auto& vertexBuffer = GetVertexBuffer();
	auto& indexBuffer  = GetIndexBuffer();
	VkBuffer vertexBufferHandle = vertexBuffer.GetHandle();

	vkCmdBindVertexBuffers(drawInfo.cmdBuffer, 0, 1, &vertexBufferHandle, offsets);
	vkCmdBindIndexBuffer(drawInfo.cmdBuffer, indexBuffer.GetHandle(), 0, m_indexBufferType);

	auto& nodeIndices = GetSceneNodeIndices();
	auto& nodes = GetNodes();
	auto& meshes = GetMeshes();
	auto& modelTransform = GetModelTransform();

	std::function<void(size_t, glm::mat4)> func = [&](size_t nodeIndex, glm::mat4 parentTransform)
	{
		assert(nodeIndex < nodes.size());

		const Node& node = nodes[nodeIndex];

		glm::mat4 curr_transform = parentTransform * node.GetLocalTransformMatrix();

		//curr_transform = glm::mat4(1.f); //TODO: added this only so the skin matrix wasnt applied twice in shader

		if (node.meshIndex.has_value())
		{
			//do rendering here.

			auto mesh = meshes[node.meshIndex.value()];

			if (drawInfo.pipelineLayout != VK_NULL_HANDLE)
			{
				vkCmdPushConstants(drawInfo.cmdBuffer, drawInfo.pipelineLayout,
					VK_SHADER_STAGE_VERTEX_BIT, 0,
					sizeof(curr_transform), &curr_transform[0]);
			}

			size_t skinIndex = 0;
			if (node.skinIndex.has_value())
			{
				skinIndex = node.skinIndex.value();
			}

			VkDeviceSize descriptorBufferOffset =
					(gMaxFramesInFlight * m_skins[skinIndex].descriptorIndex + drawInfo.currentFrame) *
						drawInfo.objectBindingSize;

			g_vkCmdSetDescriptorBufferOffsetsEXT(drawInfo.cmdBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
					   drawInfo.pipelineLayout, drawInfo.firstSetObject, drawInfo.setCount,
					   &drawInfo.objectBufferIndex, &descriptorBufferOffset);

			Model::DrawMeshPrimitives(drawInfo, mesh->m_primitives);
		}

		for (auto& childIndex : node.childrenIndices)
		{
			func(childIndex, curr_transform);
		}
	};

	for (auto& sceneNode : nodeIndices)
	{
		func(sceneNode, modelTransform);
	}
}

void GLTFModel::UpdateAnimation( const float deltaTime, const uint32_t currentFrameInFlight )
{
	if (m_currentAnimation > static_cast<uint32_t>(m_animations.size()) - 1)
	{
		return;
	}

	Animation& animation = m_animations[m_currentAnimation];
	animation.currentTime += deltaTime;
	//kind of a weird thing to do, might cause a jittery animation
	if (animation.currentTime > animation.end)
	{
		animation.currentTime -= animation.end;
	}

	for (auto& channel : animation.channels)
	{
		AnimationSampler& sampler = animation.samplers[channel.samplerIndex];

		if (sampler.interpolation != fastgltf::AnimationInterpolation::Linear)
		{
			std::cerr << "interpolation mode not supported\n";
			continue;
		}

		for (size_t i = 0; i < sampler.inputs.size() - 1; ++i)
		{
			if (animation.currentTime >= sampler.inputs[i] && animation.currentTime <= sampler.inputs[i+1])
			{
				const float t = (animation.currentTime - sampler.inputs[i]) / (sampler.inputs[i+1] - sampler.inputs[i]);

				const glm::vec4& v_k1 = sampler.outputsVec4[i+1];
				const glm::vec4& v_k = sampler.outputsVec4[i];

				switch (channel.path)
				{
					case fastgltf::AnimationPath::Translation: {
						channel.node->translation = glm::vec3(glm::mix(v_k, v_k1, t));
						break;
					}
					case fastgltf::AnimationPath::Rotation: {
						const glm::quat q1(v_k.w, v_k.x, v_k.y, v_k.z);
						const glm::quat q2(v_k1.w, v_k1.x, v_k1.y, v_k1.z);

						channel.node->rotation = glm::normalize(glm::slerp(q1, q2, t));
						break;
					}
					case fastgltf::AnimationPath::Scale: {
						channel.node->scale = glm::vec3(glm::mix(v_k, v_k1, t));
						break;
					}
					default: {
						std::cerr << "animation path not supported\n";
						break;
					}
				}
			}
		}
	}

	for (auto& node : m_nodes)
	{
		UpdateJoints(node, currentFrameInFlight);
	}
}

void GLTFModel::UpdateJoints( Node& node, const uint32_t currentFrameInFlight )
{
	if (node.skinIndex.has_value())
	{
		glm::mat4 inverse_transform = glm::inverse(node.GetNodeMatrix());
		Skin& skin = m_skins[node.skinIndex.value()];
		size_t num_joints = skin.joints.size();

		std::vector<glm::mat4> joint_matrices(num_joints);
		for (size_t i = 0; i < num_joints; ++i)
		{
			joint_matrices[i] = skin.joints[i]->GetNodeMatrix() * skin.inverseBindMatrices[i];
			joint_matrices[i] = inverse_transform * joint_matrices[i]; //the shader multiplies model matrix. That needs to be ignored with skinning
		}

		vk::Buffer& ssbo = skin.storageBuffers[currentFrameInFlight];
		memcpy(ssbo.GetMappedMemory(), joint_matrices.data(),
			joint_matrices.size() * sizeof(glm::mat4));
	}

	for (size_t childIndex : node.childrenIndices)
	{
		UpdateJoints(m_nodes[childIndex], currentFrameInFlight);
	}
}

void GLTFModel::LoadTextures( vk::TextureManager& textureManager, const std::vector<std::string>& textureNames )
{
	if (textureNames.empty())
	{
		return;
	}

	auto& meshes = GetMeshes();

	for (const auto & mesh : meshes)
	{
		for (auto & primitive : mesh->m_primitives)
		{
				std::vector<vk::TextureCreateInfo> texture_create_infos(4);
			VkImageUsageFlags imageUsage =  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;

			if (primitive.baseColorMaterialIndex.has_value())
			{
				auto baseColorIndex = primitive.baseColorMaterialIndex.value();

				vk::TextureCreateInfo CI = {};
				CI.fileName = textureNames[baseColorIndex];
				CI.format = VK_FORMAT_R8G8B8A8_SRGB;
				CI.imageUsage = imageUsage;
				CI.mipLevels = 1;
				CI.layerCount = 1;

				texture_create_infos[0] = CI;
				//grab all the texture names specific to this primitive and then request the texture manager to make a
				//layout with the bindings starting from index 0 -> n, where n is the number of textures.
			}

			if (primitive.normalMaterialIndex.has_value())
			{
				auto normalIndex = primitive.normalMaterialIndex.value();
				vk::TextureCreateInfo CI = {};
				CI.fileName = textureNames[normalIndex];
				CI.format = VK_FORMAT_R8G8B8A8_UNORM;
				CI.imageUsage = imageUsage;
				CI.mipLevels = 1;
				CI.layerCount = 1;

				texture_create_infos[1] = CI;
			}

			if (primitive.metallicRoughnessIndex.has_value())
			{
				auto mrIndex = primitive.metallicRoughnessIndex.value();

				vk::TextureCreateInfo CI = {};
				CI.fileName = textureNames[mrIndex];
				CI.format = VK_FORMAT_R8G8B8A8_UNORM;
				CI.imageUsage = imageUsage;
				CI.mipLevels = 1;
				CI.layerCount = 1;

				texture_create_infos[2] = CI;
			}

			if (primitive.ambientOcclusionIndex.has_value())
			{
				auto aoIndex = primitive.ambientOcclusionIndex.value();

				vk::TextureCreateInfo CI = {};
				CI.fileName = textureNames[aoIndex];
				CI.format = VK_FORMAT_R8G8B8A8_UNORM;
				CI.imageUsage = imageUsage;
				CI.mipLevels = 1;
				CI.layerCount = 1;

				texture_create_infos[3] = CI;
			}

			primitive.textureSetLayoutIndex = textureManager.AddTextures(texture_create_infos );
		}
	}

}

void GLTFModel::UploadSkinDescriptor( vk::DescriptorManager& descriptorManager )
{
	for (auto& skin : m_skins)
	{
		skin.descriptorIndex = descriptorManager.GetLayoutIndex(DescriptorCategory::eObject);

		vk::resourceBufferPtrs2D resourceBuffers;
		resourceBuffers.resize(gMaxFramesInFlight);

		for (uint32_t frame = 0; frame < gMaxFramesInFlight; ++frame)
		{
			resourceBuffers[frame].push_back(&skin.storageBuffers[frame]);
		}

		descriptorManager.WriteDescriptors(DescriptorCategory::eObject, skin.descriptorIndex, resourceBuffers, true);
	}

	//search through all nodes that don't have a skin index, and give them the identity skin matrix
}

template<typename T> //either uint32_t or uint16_t
void GLTFModel::CalculateTangentBitangent( std::vector<Vertex>& vertices, const std::vector<T>& indices )
{
	static_assert(std::is_same_v<T, uint16_t> || std::is_same_v<T, uint32_t>,
		"index type must be uint16_t or uint32_t!");

	for (int i = 0; i < indices.size(); i += 3)
	{
		glm::vec3& pos1 = vertices[indices[i]].pos;
		glm::vec3& pos2 = vertices[indices[i + 1]].pos;
		glm::vec3& pos3 = vertices[indices[i + 2]].pos;

		glm::vec2& uv1 = vertices[indices[i]].uv;
		glm::vec2& uv2 = vertices[indices[i + 1]].uv;
		glm::vec2& uv3 = vertices[indices[i + 2]].uv;

		glm::vec3 edge1 = pos2 - pos1;
		glm::vec3 edge2 = pos3 - pos1;

		glm::vec2 dUV1 = uv2 - uv1;
		glm::vec2 dUV2 = uv3 - uv1;

		float f_denom = (dUV1.x * dUV2.y - dUV2.x * dUV1.y);

		if (std::fabs(f_denom) > 0.001f)
		{
			float f = 1.0f / f_denom;

			glm::vec3& tan = vertices[indices[i]].tan;
			glm::vec3& bitan = vertices[indices[i]].bitan;

			tan.x = f * (dUV2.y * edge1.x - dUV1.y * edge2.x);
			tan.y = f * (dUV2.y * edge1.y - dUV1.y * edge2.y);
			tan.z = f * (dUV2.y * edge1.z - dUV1.y * edge2.z);

			bitan.x = f * (-dUV2.x * edge1.x + dUV1.x * edge2.x);
			bitan.y = f * (-dUV2.x * edge1.y + dUV1.x * edge2.y);
			bitan.z = f * (-dUV2.x * edge1.z + dUV1.x * edge2.z);

			//because the vertices are not indexed yet, each need their own copy of the tan and bitan vectors
			vertices[indices[i + 1]].tan = tan;
			vertices[indices[i + 2]].tan = tan;

			vertices[indices[i + 1]].bitan = bitan;
			vertices[indices[i + 2]].bitan = bitan;
		}
	}
}

void GLTFModel::LoadAnimations( fastgltf::Asset& asset )
{
	assert(m_nodes.empty() == false);

	m_animations.resize(asset.animations.size());

	for (size_t i = 0; i < m_animations.size(); ++i)
	{
		fastgltf::Animation& animation = asset.animations[i];

		m_animations[i].name = animation.name;
		m_animations[i].channels.resize(animation.channels.size());
		m_animations[i].samplers.resize(animation.samplers.size());

		//must parse samplers first because channels reference samplers within the animation.
		for (size_t j = 0; j < animation.samplers.size(); ++j)
		{
			fastgltf::AnimationSampler& animationSampler = animation.samplers[j];
			AnimationSampler& m_animationSampler = m_animations[i].samplers[j];

			m_animationSampler.interpolation = animationSampler.interpolation;

			fastgltf::Accessor& inputAccessor = asset.accessors[animationSampler.inputAccessor];
			m_animationSampler.inputs.resize(inputAccessor.count);
			fastgltf::copyFromAccessor<float>(asset, inputAccessor, m_animationSampler.inputs.data());

			//update start and end time within animation;
			for (float input : m_animationSampler.inputs)
			{
				m_animations[i].start = std::min(m_animations[i].start, input);
				m_animations[i].end = std::max(m_animations[i].end, input);
			}

			fastgltf::Accessor& outputAccessor = asset.accessors[animationSampler.outputAccessor];
			m_animationSampler.outputsVec4.resize(outputAccessor.count);

			//it should be that regardless of vec3 or vec4, elements are copied correctly in this function. Might need to test this.
			if (outputAccessor.type == fastgltf::AccessorType::Vec3)
			{
				size_t idx = 0;
				for (auto elem :
					fastgltf::iterateAccessor<fastgltf::math::fvec3>(asset, outputAccessor))
				{
					m_animationSampler.outputsVec4[idx++] = glm::vec4(elem.x(), elem.y(), elem.z(), 0);
				}
			}
			else
			{
				fastgltf::copyFromAccessor<fastgltf::math::fvec4>(asset, outputAccessor,
				m_animationSampler.outputsVec4.data());
			}

		}

		//parsing channels
		for (size_t j = 0; j < animation.channels.size(); ++j)
		{
			fastgltf::AnimationChannel& animationChannel = animation.channels[j];
			AnimationChannel& m_animationChannel = m_animations[i].channels[j];

			if (animationChannel.nodeIndex.has_value())
			{
				m_animationChannel.node = &m_nodes[animationChannel.nodeIndex.value()];
				m_animationChannel.path = animationChannel.path;
				m_animationChannel.samplerIndex = static_cast<uint32_t>(animationChannel.samplerIndex);
			}
			else //spec says: ignore channels with no nodes specified.
			{
				continue;
			}
		}
	}
}

void GLTFModel::LoadSkins( const vk::Device* c_device, fastgltf::Asset& asset )
{
	m_skins.resize(asset.skins.size());

	for (size_t i = 0; i < m_skins.size(); ++i)
	{
		fastgltf::Skin& skin = asset.skins[i];

		m_skins[i].name = skin.name;

		for (size_t joint : skin.joints)
		{
			m_skins[i].joints.push_back(&m_nodes[joint]);
		}

		if (skin.inverseBindMatrices.has_value()) {

			const fastgltf::Accessor& accessor = asset.accessors[skin.inverseBindMatrices.value()];
			m_skins[i].inverseBindMatrices.resize(accessor.count);
			fastgltf::copyFromAccessor<fastgltf::math::fmat4x4>(asset, accessor, m_skins[i].inverseBindMatrices.data());

			for (auto& buffer : m_skins[i].storageBuffers)
			{
				buffer = c_device->CreateBuffer(m_skins[i].inverseBindMatrices.size() * sizeof(glm::mat4),
					VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, //so that it can be written to descriptor buffer
					VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
					 m_skins[i].inverseBindMatrices.data());
				//TODO: persistently mapped to make coherent updates easier. ideally, youd want device_local memory.
				buffer.Map();
			}
		}


	}
}

void GLTFModel::LoadMeshes( fastgltf::Asset& asset, std::vector<Vertex>& vertexBuffer,
	std::vector<uint32_t>& indexBuffer )
{

	for (size_t i = 0; i < asset.meshes.size(); ++i)
	{
		fastgltf::Mesh& mesh = asset.meshes[i];

		std::shared_ptr<Mesh> newMesh = std::make_shared<Mesh>();

		newMesh->m_name = mesh.name;

		for (auto& primitive : mesh.primitives)
		{
			if (primitive.type != fastgltf::PrimitiveType::Triangles)
			{
				std::cerr << "primitive must be triangulated!\n";
				throw std::runtime_error("GLTFModel::LoadMeshes() Failed!\n");
			}

			Primitive newPrim   = {};
			newPrim.firstIndex  = static_cast<uint32_t>(indexBuffer.size());
			newPrim.firstVertex = static_cast<uint32_t>(vertexBuffer.size());
			newPrim.indexCount  = 0;
			newPrim.vertexCount = 0;
			fastgltf::Material& p_material = asset.materials[primitive.materialIndex.value()];
			fastgltf::PBRData& p_pbr = p_material.pbrData;

			if (p_pbr.baseColorTexture.has_value())
			{
				newPrim.baseColorMaterialIndex = p_pbr.baseColorTexture.value().textureIndex;
			}

			if (p_material.normalTexture.has_value())
			{
				newPrim.normalMaterialIndex = p_material.normalTexture.value().textureIndex;
			}

			if (p_pbr.metallicRoughnessTexture.has_value())
			{
				newPrim.metallicRoughnessIndex = p_pbr.metallicRoughnessTexture.value().textureIndex;
			}

			if (p_material.occlusionTexture.has_value())
			{
				newPrim.ambientOcclusionIndex = p_material.occlusionTexture.value().textureIndex;
			}

			//vertex
			{
				//positions
				auto positionAttrib = primitive.findAttribute("POSITION");
				if (positionAttrib != primitive.attributes.end())
				{
					fastgltf::Accessor& posAccessor = asset.accessors[positionAttrib->accessorIndex];

					newPrim.vertexCount = static_cast<uint32_t>(posAccessor.count);

					vertexBuffer.resize(newPrim.vertexCount + newPrim.firstVertex);

					//this is possible with Options::LoadExternalBuffers
					fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(asset, posAccessor,
						[&](fastgltf::math::fvec3 pos, size_t idx)
						{
							vertexBuffer[newPrim.firstVertex + idx].pos = glm::make_vec3(pos.data());
							vertexBuffer[newPrim.firstVertex + idx].nrm = glm::vec3(0);
							vertexBuffer[newPrim.firstVertex + idx].uv  = glm::vec2(0);
						});
				}
				else
				{
					throw std::runtime_error("Primitive should have position attributes\n");
				}

				auto normAttrib = primitive.findAttribute("NORMAL");
				if (normAttrib != primitive.attributes.end())
				{
					fastgltf::Accessor& normalAccessor = asset.accessors[normAttrib->accessorIndex];
					fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec3>(asset, normalAccessor,
						[&](fastgltf::math::fvec3 norm, size_t idx)
						{
							vertexBuffer[newPrim.firstVertex + idx].nrm = glm::make_vec3(norm.data());
						});

				}

				//NOTE: might be multiple texcoord_
				//texcoord_0 usually denotes the base color, however.
				auto texCoordAttrib = primitive.findAttribute("TEXCOORD_" + std::to_string(0));
				if (texCoordAttrib != primitive.attributes.end())
				{
					fastgltf::Accessor& texCoordAccessor = asset.accessors[texCoordAttrib->accessorIndex];
					fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec2>(asset, texCoordAccessor,
						[&](fastgltf::math::fvec2 uv, size_t idx){
							vertexBuffer[newPrim.firstVertex + idx].uv = glm::make_vec2(uv.data());
						});
				}

				auto jointAttrib = primitive.findAttribute("JOINTS_0");
				if (jointAttrib != primitive.attributes.end())
				{
					fastgltf::Accessor& jointIndicesAccessor = asset.accessors[jointAttrib->accessorIndex];
					fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(asset, jointIndicesAccessor,
						[&](fastgltf::math::fvec4 joint, size_t idx) {
							vertexBuffer[newPrim.firstVertex + idx].jointIndices = glm::make_vec4(joint.data());
						});
				}

				auto weightAttrib = primitive.findAttribute("WEIGHTS_0");
				if (weightAttrib != primitive.attributes.end())
				{
					fastgltf::Accessor& weightAccessor = asset.accessors[weightAttrib->accessorIndex];
					fastgltf::iterateAccessorWithIndex<fastgltf::math::fvec4>(asset, weightAccessor,
						[&](fastgltf::math::fvec4 weight, size_t idx) {
							vertexBuffer[newPrim.firstVertex + idx].jointWeights = glm::make_vec4(weight.data());
						});
				}
			}
			//end of vertex

			//indices
			{
				fastgltf::Accessor& accessor = asset.accessors[primitive.indicesAccessor.value()];
				if (accessor.bufferViewIndex.has_value() == false)
				{
					throw std::runtime_error("gltf asset should have an index buffer\n");
				}

				newPrim.indexCount = static_cast<uint32_t>(accessor.count);

				if ((accessor.componentType == fastgltf::ComponentType::UnsignedByte) ||
					(accessor.componentType == fastgltf::ComponentType::UnsignedShort))
				{
					std::vector<uint16_t> buf(newPrim.indexCount);
					fastgltf::copyFromAccessor<uint16_t>(asset, accessor, buf.data());

					m_indexBufferType = VK_INDEX_TYPE_UINT16;

					for (auto& index : buf)
					{
						indexBuffer.push_back(index);
					}
				}
				else if (accessor.componentType == fastgltf::ComponentType::UnsignedInt)
				{
					std::vector<uint32_t> buf(newPrim.indexCount);
					fastgltf::copyFromAccessor<uint32_t>(asset, accessor, buf.data());

					for (auto& index : buf)
					{
						indexBuffer.push_back(index);
					}
				}
				else
				{
					std::cerr << "gltf asset is using unspecified component type for indices\n";
					throw std::runtime_error("GLTFModel::LoadMeshes() Failed!\n");
				}
			}
			//end of indices

			newMesh->m_primitives.push_back(newPrim);
		}

		AddMesh(newMesh);
	}
}

std::string GLTFModel::LoadImage(const fastgltf::Image& image )
{
	std::string fileName;

	std::visit(fastgltf::visitor
	{
		[](auto& arg) {},
		[&](const fastgltf::sources::URI& filePath) {
			assert(filePath.fileByteOffset == 0);
			fileName = filePath.uri.string();
		},
	}, image.data);

	return fileName;
}


