/*
 * hola.h — Umbrella header for Hola Agent Core.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/**
 * hola.h — Umbrella header for Hola Agent Core.
 */

#ifndef HOLA_H
#define HOLA_H

#include "agent.h"
#include "agent_callbacks.h"
#include "agent_config.h"
#include "command_runner.h"
#include "command_safety.h"
#include "context_compressor.h"
#include "decision.h"
#include "user_input.h"
#include "diff_patch.h"
#include "error_classifier.h"
#include "file_editor.h"
#include "hola_dir.h"
#include "memory_manager.h"
#include "memory_provider.h"
#include "message.h"
#include "mcp_client.h"
#include "path_safety.h"
#include "project_memory.h"
#include "prompt_builder.h"
#include "provider.h"
#include "provider_capabilities.h"
#include "rag.h"
#include "rag_optimizer.h"
#include "retry_engine.h"
#include "session_db.h"
#include "skills.h"
#include "subagent.h"
#include "snapshot.h"
#include "task_planner.h"
#include "token_estimator.h"
#include "tool.h"
#include "tool_registry.h"
#include "plugin.h"

#endif /* HOLA_H */
